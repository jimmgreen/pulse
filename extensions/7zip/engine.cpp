#include "archive_paths.h"
#include "create_budget.h"
#include "engine.h"
#include "sevenzip_com.h"
#include "extract_plan.h"
#include <bcrypt.h>
#include <winioctl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_set>

#if PULSE_HAS_RUST_ARCHIVE
#include "pulse_archive.h"
#endif

namespace engine {
namespace {
using namespace sevenzip;
namespace fs = std::filesystem;

constexpr size_t kMaxCreateItems = 1000000;
constexpr unsigned kMaxNestDepth = 2;

bool IsCancelled(const Cancelled& cancelled) noexcept {
    try { return cancelled && cancelled(); } catch (...) { return true; }
}
std::wstring Lower(std::wstring text) {
    for (auto& c : text) c = static_cast<wchar_t>(towlower(c));
    return text;
}
std::string Narrow(const std::wstring& text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(std::max(n, 0)), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring LongPath(const std::wstring& path) {
    if (path.rfind(L"\\\\?\\", 0) == 0 || path.size() < 240) return path;
    if (path.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + path.substr(2);
    return L"\\\\?\\" + path;
}
uint64_t Number(const PROPVARIANT& value) {
    switch (value.vt) {
    case VT_UI8: return value.uhVal.QuadPart;
    case VT_UI4: return value.ulVal;
    case VT_UI2: return value.uiVal;
    case VT_UI1: return value.bVal;
    case VT_I8: return static_cast<uint64_t>(value.hVal.QuadPart);
    case VT_I4: return static_cast<uint64_t>(value.lVal);
    default: return 0;
    }
}
bool Bool(const PROPVARIANT& value) { return value.vt == VT_BOOL && value.boolVal != VARIANT_FALSE; }
std::wstring String(const PROPVARIANT& value) { return value.vt == VT_BSTR && value.bstrVal ? std::wstring(value.bstrVal, dyn::BstrLen(value.bstrVal)) : std::wstring{}; }

// ---- handlers ---------------------------------------------------------------
struct Handler {
    std::wstring name, lower;
    GUID cls{};
    std::vector<std::wstring> extensions;  // lowercase, no dot
    bool update = false;
};
const std::vector<Handler>& Handlers() {
    static std::once_flag once;
    static std::vector<Handler> handlers;
    std::call_once(once, [] {
        unsigned count = 0;
        if (dyn::GetNumberOfFormats(&count) != S_OK || count > 512) return;
        for (unsigned i = 0; i < count; ++i) {
            Variant name, cls, ext, update;
            if (dyn::GetHandlerProperty2(i, kHandlerName, &name.value) != S_OK || name.value.vt != VT_BSTR) continue;
            if (dyn::GetHandlerProperty2(i, kHandlerClassID, &cls.value) != S_OK || cls.value.vt != VT_BSTR ||
                dyn::BstrByteLen(cls.value.bstrVal) != sizeof(GUID)) continue;
            Handler handler;
            handler.name = String(name.value);
            handler.lower = Lower(handler.name);
            std::memcpy(&handler.cls, cls.value.bstrVal, sizeof(GUID));
            if (dyn::GetHandlerProperty2(i, kHandlerExtension, &ext.value) == S_OK) {
                std::wstring list = Lower(String(ext.value));
                size_t start = 0;
                while (start < list.size()) {
                    const auto end = list.find(L' ', start);
                    auto item = list.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
                    if (!item.empty()) handler.extensions.push_back(item);
                    if (end == std::wstring::npos) break;
                    start = end + 1;
                }
            }
            if (dyn::GetHandlerProperty2(i, kHandlerUpdate, &update.value) == S_OK) handler.update = Bool(update.value);
            handlers.push_back(std::move(handler));
        }
    });
    return handlers;
}
const Handler* FindHandler(std::wstring_view lower_name) {
    for (const auto& handler : Handlers()) if (handler.lower == lower_name) return &handler;
    return nullptr;
}
// Single-stream wrappers: their one item may be an archive itself.
bool IsWrapper(const std::wstring& lower) {
    return lower == L"gzip" || lower == L"bzip2" || lower == L"xz" || lower == L"lzma" || lower == L"z" ||
           lower == L"split" || lower == L"zstd" || lower == L"lz4" || lower == L"lzip";
}
std::wstring Extension(const std::wstring& name) {
    const auto dot = name.find_last_of(L'.');
    const auto slash = name.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return {};
    return Lower(name.substr(dot + 1));
}
std::vector<const Handler*> Candidates(const std::wstring& file_name) {
    std::vector<const Handler*> list;
    const auto add = [&](const Handler* handler) {
        if (handler && std::find(list.begin(), list.end(), handler) == list.end()) list.push_back(handler);
    };
    const auto ext = Extension(file_name);
    if (!ext.empty() && std::all_of(ext.begin(), ext.end(), iswdigit)) add(FindHandler(L"split"));
    for (const auto& handler : Handlers())
        if (!ext.empty() && std::find(handler.extensions.begin(), handler.extensions.end(), ext) != handler.extensions.end()) add(&handler);
    for (const auto* name : {L"7z", L"zip", L"rar5", L"rar", L"tar", L"gzip", L"xz", L"bzip2", L"iso", L"udf", L"cab", L"wim", L"arj", L"lzh"})
        add(FindHandler(name));
    return list;
}

// ---- streams & budgets ------------------------------------------------------
constexpr uint64_t kDiskRecheckBytes = 4ull << 20;

uint64_t SaturatingAdd(uint64_t a, uint64_t b) noexcept {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

void ClearDirectoryContents(const fs::path& dir) noexcept {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (fs::remove_all(entry.path(), ec) == static_cast<std::uintmax_t>(-1) || ec) {
            ec.clear();
            for (fs::recursive_directory_iterator it(entry.path(), ec), end; it != end; it.increment(ec))
                SetFileAttributesW(LongPath(it->path().wstring()).c_str(), FILE_ATTRIBUTE_NORMAL);
            SetFileAttributesW(LongPath(entry.path().wstring()).c_str(), FILE_ATTRIBUTE_NORMAL);
            fs::remove_all(entry.path(), ec);
        }
    }
}

enum class LimitReason { None, Size, Entries, Paths, DiskSpace, Duration };

class BudgetTracker {
    ULONGLONG start_tick_ = GetTickCount64();
    std::atomic<uint64_t> total_written_{0};
    std::atomic<bool> limit_reached_{false};
    std::atomic<int> reason_{static_cast<int>(LimitReason::None)};
    std::mutex disk_lock_;
    std::wstring last_disk_dir_;
    uint64_t since_disk_check_ = 0;
    bool disk_checked_ = false;
    std::atomic<uint64_t> shortfall_{0};
    std::atomic<bool> disk_unknown_{false};
public:
    Budget budget;
    explicit BudgetTracker(const Budget& value) : budget(value) {}

    void Trip(LimitReason reason) noexcept {
        int expected = static_cast<int>(LimitReason::None);
        reason_.compare_exchange_strong(expected, static_cast<int>(reason));
        limit_reached_.store(true, std::memory_order_release);
    }
    bool Exceeded() const noexcept { return limit_reached_.load(std::memory_order_acquire); }
    LimitReason Reason() const noexcept { return static_cast<LimitReason>(reason_.load(std::memory_order_acquire)); }
    uint64_t TotalWritten() const noexcept { return total_written_.load(std::memory_order_relaxed); }

    bool CheckTime() noexcept {
        if (Exceeded()) return false;
        if (budget.max_duration_ms > 0 && GetTickCount64() - start_tick_ > budget.max_duration_ms) {
            Trip(LimitReason::Duration);
            return false;
        }
        return true;
    }

    bool CheckDisk(const std::wstring& dir, uint64_t needed, bool force) noexcept {
        if (budget.min_free_disk_bytes == 0 || dir.empty()) return true;
        std::lock_guard guard(disk_lock_);
        const bool same_dir = disk_checked_ && last_disk_dir_ == dir;
        if (!force && same_dir && SaturatingAdd(since_disk_check_, needed) < kDiskRecheckBytes) {
            since_disk_check_ += needed;
            return true;
        }
        ULARGE_INTEGER available{};
        if (!GetDiskFreeSpaceExW(LongPath(dir).c_str(), &available, nullptr, nullptr)) {
            disk_unknown_.store(true);
            Trip(LimitReason::DiskSpace);
            return false;
        }
        if (available.QuadPart < budget.min_free_disk_bytes ||
            available.QuadPart - budget.min_free_disk_bytes < needed) {
            shortfall_.store(SaturatingAdd(budget.min_free_disk_bytes, needed) - available.QuadPart);
            Trip(LimitReason::DiskSpace);
            return false;
        }
        last_disk_dir_ = dir;
        disk_checked_ = true;
        since_disk_check_ = 0;
        return true;
    }

    bool Charge(const std::wstring& dir, uint64_t single_desired, uint64_t delta, bool force_disk) noexcept {
        if (!CheckTime()) return false;
        if (single_desired > budget.max_single_bytes) {
            Trip(LimitReason::Size);
            return false;
        }
        if (delta == 0) return true;
        uint64_t current = total_written_.load(std::memory_order_relaxed);
        for (;;) {
            if (SaturatingAdd(current, delta) > budget.max_total_bytes) {
                Trip(LimitReason::Size);
                return false;
            }
            if (total_written_.compare_exchange_weak(current, current + delta, std::memory_order_relaxed)) break;
        }
        if (!CheckDisk(dir, delta, force_disk)) {
            total_written_.fetch_sub(delta, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    std::string ErrorMessage() const {
        switch (Reason()) {
        case LimitReason::DiskSpace:
            if (disk_unknown_.load()) return "Cannot query free disk space";
            return "Insufficient free disk space: " + std::to_string(shortfall_.load());
        case LimitReason::Duration: return "Archive operation timed out";
        case LimitReason::Entries: return "Archive has too many entries";
        case LimitReason::Paths: return "Archive entry paths exceed memory budget";
        default: return "Archive exceeds size budget";
        }
    }
};

class FileIn final : public IInStream, public RefCounted<FileIn> {
    HANDLE file_;
    const Cancelled& cancelled_;
    BudgetTracker* tracker_;
public:
    FileIn(HANDLE file, const Cancelled& cancelled, BudgetTracker* tracker = nullptr)
        : file_(file), cancelled_(cancelled), tracker_(tracker) {}
    ~FileIn() override { CloseHandle(file_); }
    static FileIn* Open(const std::wstring& path, const Cancelled& cancelled, BudgetTracker* tracker = nullptr) {
        HANDLE file = CreateFileW(LongPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        return file == INVALID_HANDLE_VALUE ? nullptr : new FileIn(file, cancelled, tracker);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != IID_IUnknown && id != kIID_InStream && id != kIID_SequentialIn) return E_NOINTERFACE;
        *out = static_cast<IInStream*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE Read(void* data, UInt32 size, UInt32* read) noexcept override {
        if (read) *read = 0;
        if (IsCancelled(cancelled_)) return E_ABORT;
        if (tracker_ && !tracker_->CheckTime()) return E_ABORT;
        DWORD done = 0;
        if (!ReadFile(file_, data, std::min<UInt32>(size, 4u << 20), &done, nullptr)) return HRESULT_FROM_WIN32(GetLastError());
        if (read) *read = done;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek(Int64 offset, UInt32 origin, UInt64* position) noexcept override {
        if (origin > FILE_END) return STG_E_INVALIDFUNCTION;
        LARGE_INTEGER move{}, result{};
        move.QuadPart = offset;
        if (!SetFilePointerEx(file_, move, &result, origin)) return HRESULT_FROM_WIN32(GetLastError());
        if (position) *position = static_cast<UInt64>(result.QuadPart);
        return S_OK;
    }
};

// Plain file output; also the base of one volume or wrapper temp stream.
class FileOut final : public IOutStream, public RefCounted<FileOut> {
    HANDLE file_;
    const Cancelled& cancelled_;
    BudgetTracker* tracker_ = nullptr;
    std::wstring volume_dir_;
    uint64_t position_ = 0, max_extent_ = 0, written_calls_ = 0, charged_ = 0;
    DWORD write_error_ = 0, flush_error_ = 0;
public:
    FileOut(HANDLE file, const Cancelled& cancelled, BudgetTracker* tracker = nullptr, std::wstring volume_dir = {})
        : file_(file), cancelled_(cancelled), tracker_(tracker), volume_dir_(std::move(volume_dir)) {}
    DWORD WriteError() const noexcept { return write_error_; }
    DWORD FlushError() const noexcept { return flush_error_; }
    ~FileOut() override { AbortClose(); }
    void AbortClose() noexcept {
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
    }
    bool Close() {
        if (file_ == INVALID_HANDLE_VALUE) return false;
        const bool ok = FlushFileBuffers(file_) != FALSE;
        if (!ok) flush_error_ = GetLastError();
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
        return ok;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != IID_IUnknown && id != kIID_OutStream && id != kIID_SequentialOut) return E_NOINTERFACE;
        *out = static_cast<IOutStream*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE Write(const void* data, UInt32 size, UInt32* written) noexcept override {
        if (written) *written = 0;
        if (IsCancelled(cancelled_) || file_ == INVALID_HANDLE_VALUE) return E_ABORT;
        if (size == 0) return !tracker_ || tracker_->CheckTime() ? S_OK : (AbortClose(), E_ABORT);
        if (position_ > UINT64_MAX - size) {
            if (tracker_) tracker_->Trip(LimitReason::Size);
            AbortClose();
            return E_ABORT;
        }
        const uint64_t next_pos = position_ + size;
        const uint64_t next_calls = SaturatingAdd(written_calls_, size);
        const uint64_t next_extent = std::max(max_extent_, next_pos);
        const uint64_t desired = std::max(next_calls, next_extent);
        if (tracker_) {
            const uint64_t delta = desired > charged_ ? desired - charged_ : 0;
            if (!tracker_->Charge(volume_dir_, desired, delta, false)) {
                AbortClose();
                return E_ABORT;
            }
            charged_ = desired;
        }
        DWORD done = 0;
        if (!WriteFile(file_, data, size, &done, nullptr)) {
            write_error_ = GetLastError();
            return HRESULT_FROM_WIN32(write_error_);
        }
        position_ += done;
        written_calls_ = SaturatingAdd(written_calls_, done);
        max_extent_ = std::max(max_extent_, position_);
        if (written) *written = done;
        if (done != size) {
            if (!write_error_) write_error_ = ERROR_WRITE_FAULT;
            return STG_E_WRITEFAULT;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek(Int64 offset, UInt32 origin, UInt64* position) noexcept override {
        if (file_ == INVALID_HANDLE_VALUE) return E_ABORT;
        if (origin > FILE_END) return STG_E_INVALIDFUNCTION;
        LARGE_INTEGER move{}, result{};
        move.QuadPart = offset;
        if (!SetFilePointerEx(file_, move, &result, origin)) return HRESULT_FROM_WIN32(GetLastError());
        position_ = static_cast<uint64_t>(result.QuadPart);
        if (position) *position = position_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSize(UInt64 size) noexcept override {
        if (IsCancelled(cancelled_) || file_ == INVALID_HANDLE_VALUE) return E_ABORT;
        if (size > static_cast<UInt64>(INT64_MAX)) {
            if (tracker_) tracker_->Trip(LimitReason::Size);
            AbortClose();
            return tracker_ ? E_ABORT : E_INVALIDARG;
        }
        if (tracker_) {
            const uint64_t next_extent = std::max<uint64_t>(max_extent_, size);
            const uint64_t desired = std::max<uint64_t>(written_calls_, next_extent);
            const uint64_t delta = desired > charged_ ? desired - charged_ : 0;
            if (!tracker_->Charge(volume_dir_, std::max<uint64_t>(desired, size), delta, delta > 0)) {
                AbortClose();
                return E_ABORT;
            }
            charged_ = std::max(charged_, desired);
        }
        FILE_END_OF_FILE_INFO info{};
        info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
        if (!SetFileInformationByHandle(file_, FileEndOfFileInfo, &info, sizeof(info))) return HRESULT_FROM_WIN32(GetLastError());
        max_extent_ = size;
        return S_OK;
    }
};

// name.001, name.002 ... of `volume` bytes each; seekable like one stream.
class VolumesOut final : public IOutStream, public RefCounted<VolumesOut> {
    std::wstring base_;
    uint64_t volume_, position_ = 0, length_ = 0;
    std::vector<HANDLE> files_;
    const Cancelled& cancelled_;
    DWORD write_error_ = 0, flush_error_ = 0;
    HANDLE Volume(size_t index) {
        while (files_.size() <= index) {
            wchar_t suffix[16];
            swprintf_s(suffix, L".%03zu", files_.size() + 1);
            HANDLE file = CreateFileW(LongPath(base_ + suffix).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                write_error_ = GetLastError();
                return INVALID_HANDLE_VALUE;
            }
            files_.push_back(file);
        }
        return files_[index];
    }
public:
    std::vector<std::wstring> names;
    DWORD WriteError() const noexcept { return write_error_; }
    DWORD FlushError() const noexcept { return flush_error_; }
    VolumesOut(std::wstring base, uint64_t volume, const Cancelled& cancelled)
        : base_(std::move(base)), volume_(volume), cancelled_(cancelled) {}
    ~VolumesOut() override { for (HANDLE file : files_) CloseHandle(file); }
    bool Close() {
        bool ok = true;
        names.clear();
        for (size_t i = 0; i < files_.size(); ++i) {
            if (!FlushFileBuffers(files_[i]) && !flush_error_) flush_error_ = GetLastError();
            ok = flush_error_ == 0 && ok;
            CloseHandle(files_[i]);
            wchar_t suffix[16];
            swprintf_s(suffix, L".%03zu", i + 1);
            names.push_back(base_ + suffix);
        }
        files_.clear();
        return ok;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != IID_IUnknown && id != kIID_OutStream && id != kIID_SequentialOut) return E_NOINTERFACE;
        *out = static_cast<IOutStream*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE Write(const void* data, UInt32 size, UInt32* written) noexcept override {
        if (written) *written = 0;
        if (IsCancelled(cancelled_)) return E_ABORT;
        const auto* bytes = static_cast<const uint8_t*>(data);
        UInt32 total = 0;
        while (total < size) {
            const size_t index = static_cast<size_t>(position_ / volume_);
            const uint64_t offset = position_ % volume_;
            const UInt32 chunk = static_cast<UInt32>(std::min<uint64_t>(size - total, volume_ - offset));
            HANDLE file = Volume(index);
            if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(write_error_ ? write_error_ : GetLastError());
            LARGE_INTEGER move{};
            move.QuadPart = static_cast<LONGLONG>(offset);
            DWORD done = 0;
            if (!SetFilePointerEx(file, move, nullptr, FILE_BEGIN) || !WriteFile(file, bytes + total, chunk, &done, nullptr) || done != chunk) {
                write_error_ = GetLastError();
                if (!write_error_) write_error_ = ERROR_WRITE_FAULT;
                return HRESULT_FROM_WIN32(write_error_);
            }
            total += chunk;
            position_ += chunk;
            length_ = std::max(length_, position_);
        }
        if (written) *written = total;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek(Int64 offset, UInt32 origin, UInt64* position) noexcept override {
        const Int64 base = origin == FILE_BEGIN ? 0 : origin == FILE_CURRENT ? static_cast<Int64>(position_)
                         : origin == FILE_END ? static_cast<Int64>(length_) : -1;
        if (base < 0 || base + offset < 0) return STG_E_INVALIDFUNCTION;
        position_ = static_cast<uint64_t>(base + offset);
        if (position) *position = position_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSize(UInt64 size) noexcept override {
        length_ = size;
        const size_t keep = size == 0 ? 1 : static_cast<size_t>((size + volume_ - 1) / volume_);
        for (size_t i = 0; i < files_.size(); ++i) {
            FILE_END_OF_FILE_INFO info{};
            info.EndOfFile.QuadPart = i + 1 < keep ? static_cast<LONGLONG>(volume_)
                : i + 1 == keep ? static_cast<LONGLONG>(size - volume_ * i) : 0;
            if (!SetFileInformationByHandle(files_[i], FileEndOfFileInfo, &info, sizeof(info))) {
                write_error_ = GetLastError();
                return HRESULT_FROM_WIN32(write_error_);
            }
        }
        return S_OK;
    }
};

// ---- opening ----------------------------------------------------------------
struct PasswordState {
    const AskPassword* ask = nullptr;
    std::wstring value;
    bool known = false, asked = false, refused = false;
    ~PasswordState() {
        if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
    }
    HRESULT Get(BSTR* out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!known) {
            asked = true;
            std::wstring entered;
            if (!ask || !*ask || !(*ask)(false, entered)) { refused = true; return E_ABORT; }
            value = std::move(entered);
            known = true;
        }
        *out = dyn::AllocBstr(value.c_str());
        return *out ? S_OK : E_OUTOFMEMORY;
    }
};

class OpenCallback final : public IArchiveOpenCallback, public IArchiveOpenVolumeCallback,
                           public ICryptoGetTextPassword, public RefCounted<OpenCallback> {
    fs::path folder_;
    std::wstring name_;
    const Cancelled& cancelled_;
    PasswordState& password_;
    BudgetTracker& tracker_;
public:
    OpenCallback(const fs::path& path, const Cancelled& cancelled, PasswordState& password, BudgetTracker& tracker)
        : folder_(archive_paths::Parent(path)), name_(path.filename().wstring()), cancelled_(cancelled), password_(password), tracker_(tracker) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == IID_IUnknown || id == kIID_OpenCallback) *out = static_cast<IArchiveOpenCallback*>(this);
        else if (id == kIID_OpenVolumeCallback) *out = static_cast<IArchiveOpenVolumeCallback*>(this);
        else if (id == kIID_GetTextPassword) *out = static_cast<ICryptoGetTextPassword*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE SetTotal(const UInt64*, const UInt64*) noexcept override {
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCompleted(const UInt64*, const UInt64*) noexcept override {
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetProperty(PROPID id, PROPVARIANT* value) noexcept override {
        if (!value) return E_POINTER;
        PropVariantInit(value);
        if (id == kpidName) {
            value->vt = VT_BSTR;
            value->bstrVal = dyn::AllocBstr(name_.c_str());
            return value->bstrVal ? S_OK : E_OUTOFMEMORY;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStream(const wchar_t* name, IInStream** stream) noexcept override {
        if (!stream) return E_POINTER;
        *stream = nullptr;
        if (IsCancelled(cancelled_) || !tracker_.CheckTime()) return E_ABORT;
        if (!name || wcschr(name, L'\\') || wcschr(name, L'/') || wcsstr(name, L"..")) return S_FALSE;
        try {
            auto* file = FileIn::Open((folder_ / name).wstring(), cancelled_, &tracker_);
            if (!file) return S_FALSE;
            name_ = name;
            *stream = file;
            return S_OK;
        } catch (...) { return E_FAIL; }
    }
    HRESULT STDMETHODCALLTYPE CryptoGetTextPassword(BSTR* out) noexcept override {
        try { return password_.Get(out); } catch (...) { return E_FAIL; }
    }
};

struct ArchiveRelease { void operator()(IInArchive* value) const { if (value) { value->Close(); value->Release(); } } };
using ArchivePtr = std::unique_ptr<IInArchive, ArchiveRelease>;

class TempFolder {
    fs::path path_;
public:
    TempFolder() = default;
    TempFolder(const TempFolder&) = delete;
    TempFolder& operator=(const TempFolder&) = delete;
    ~TempFolder() {
        if (path_.empty()) return;
        std::error_code ec;
        if (fs::remove_all(path_, ec) == static_cast<std::uintmax_t>(-1) || ec) {
            ClearDirectoryContents(path_);
            SetFileAttributesW(LongPath(path_.wstring()).c_str(), FILE_ATTRIBUTE_NORMAL);
            RemoveDirectoryW(LongPath(path_.wstring()).c_str());
        }
    }
    // In `parent`, else PULSE_7ZIP_TEMP, else the user's temporary folder. When that is refused
    // (security software may block writes to %TEMP%), a hidden folder in `fallback` is used.
    const fs::path& Create(const fs::path& parent = {}, const fs::path& fallback = {}) {
        fs::path root = parent;
        if (root.empty()) {
            wchar_t buffer[MAX_PATH + 1]{};
            const DWORD length = GetEnvironmentVariableW(L"PULSE_7ZIP_TEMP", buffer, MAX_PATH);
            if (!length || length >= MAX_PATH) GetTempPathW(MAX_PATH, buffer);
            root = buffer;
        }
        DWORD error = TryCreate(root);
        if (path_.empty() && parent.empty() && !fallback.empty()) {
            error = TryCreate(fallback);
            if (!path_.empty()) SetFileAttributesW(path_.c_str(), FILE_ATTRIBUTE_HIDDEN);
        }
        if (path_.empty()) throw fs::filesystem_error("cannot create a temporary folder", root,
            std::error_code(static_cast<int>(error), std::system_category()));
        return path_;
    }
private:
    DWORD TryCreate(const fs::path& root) {
        DWORD error = ERROR_SUCCESS;
        for (int attempt = 0; attempt < 100 && path_.empty(); ++attempt) {
            auto candidate = root / (L".PulseZip-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                               std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(attempt));
            if (CreateDirectoryW(LongPath(candidate.wstring()).c_str(), nullptr)) path_ = candidate;
            else if ((error = GetLastError()) != ERROR_ALREADY_EXISTS) break;
        }
        return error;
    }
};

struct Opened {
    // Declared first so temp folders are removed only after inner/outer archives close handles.
    std::vector<std::unique_ptr<TempFolder>> temps;
    std::vector<ArchivePtr> outers;
    ArchivePtr archive;
    std::wstring format;
    bool nested = false;
};

// Extracts item 0 of a wrapper format into `target` (used for nesting).
class SingleOut final : public IArchiveExtractCallback, public ICryptoGetTextPassword, public RefCounted<SingleOut> {
    std::wstring target_, volume_dir_;
    const Cancelled& cancelled_;
    PasswordState& password_;
    BudgetTracker& tracker_;
    std::unique_ptr<FileOut, ComRelease<FileOut>> stream_;
public:
    Int32 result = kOpOk;
    SingleOut(std::wstring target, std::wstring volume_dir, const Cancelled& cancelled, PasswordState& password, BudgetTracker& tracker)
        : target_(std::move(target)), volume_dir_(std::move(volume_dir)), cancelled_(cancelled), password_(password), tracker_(tracker) {}
    void CloseStream() noexcept {
        if (stream_) {
            stream_->AbortClose();
            stream_.reset();
        }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == IID_IUnknown || id == kIID_ExtractCallback || id == kIID_Progress) *out = static_cast<IArchiveExtractCallback*>(this);
        else if (id == kIID_GetTextPassword) *out = static_cast<ICryptoGetTextPassword*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE SetTotal(UInt64) noexcept override {
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCompleted(const UInt64*) noexcept override {
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStream(UInt32, ISequentialOutStream** out, Int32 mode) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        CloseStream();
        if (IsCancelled(cancelled_) || !tracker_.CheckTime()) return E_ABORT;
        if (mode != kAskExtract) return S_OK;
        if (!tracker_.CheckDisk(volume_dir_, 0, true)) return E_ABORT;
        HANDLE file = CreateFileW(LongPath(target_).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        try {
            stream_.reset(new FileOut(file, cancelled_, &tracker_, volume_dir_));
            stream_->AddRef();
            *out = stream_.get();
        } catch (...) { CloseHandle(file); return E_OUTOFMEMORY; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PrepareOperation(Int32) noexcept override {
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOperationResult(Int32 value) noexcept override {
        result = value;
        CloseStream();
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE CryptoGetTextPassword(BSTR* out) noexcept override {
        try { return password_.Get(out); } catch (...) { return E_FAIL; }
    }
};

ArchivePtr Create(const Handler& handler) {
    IInArchive* raw = nullptr;
    if (dyn::CreateObject(&handler.cls, &kIID_InArchive, reinterpret_cast<void**>(&raw)) != S_OK || !raw) return nullptr;
    return ArchivePtr(raw);
}

Status OpenFile(const fs::path& path, const Cancelled& cancelled, PasswordState& password, BudgetTracker& tracker,
                Opened& out, unsigned depth) {
    if (!tracker.CheckTime()) return Status::LimitReached;
    std::unique_ptr<FileIn, ComRelease<FileIn>> stream(FileIn::Open(path.wstring(), cancelled, &tracker));
    if (!stream) return Status::IoError;
    for (const Handler* handler : Candidates(path.filename().wstring())) {
        if (IsCancelled(cancelled)) return Status::Cancelled;
        if (!tracker.CheckTime()) return Status::LimitReached;
        auto archive = Create(*handler);
        if (!archive) continue;
        if (tracker.budget.zip_code_page && handler->lower == L"zip") {
            ISetProperties* raw = nullptr;
            if (archive->QueryInterface(kIID_SetProperties, reinterpret_cast<void**>(&raw)) != S_OK || !raw)
                return Status::Unsupported;
            std::unique_ptr<ISetProperties, ComRelease<ISetProperties>> props(raw);
            const wchar_t* key = L"cp";
            PROPVARIANT page{};
            page.vt = VT_UI4;
            page.ulVal = tracker.budget.zip_code_page;
            if (props->SetProperties(&key, &page, 1) != S_OK) return Status::Unsupported;
        }
        if (stream->Seek(0, FILE_BEGIN, nullptr) != S_OK) return Status::IoError;
        std::unique_ptr<OpenCallback, ComRelease<OpenCallback>> callback(new OpenCallback(path, cancelled, password, tracker));
        const UInt64 scan = 1u << 20;
        const HRESULT opened = archive->Open(stream.get(), &scan, callback.get());
        if (IsCancelled(cancelled)) return Status::Cancelled;
        if (tracker.Exceeded()) return Status::LimitReached;
        if (opened == E_ABORT && !password.refused) return Status::Cancelled;
        if (password.refused) return Status::NeedPassword;
        if (opened != S_OK) {
            if (password.asked && password.known && (handler->lower == L"7z" || handler->lower.rfind(L"rar", 0) == 0))
                return Status::WrongPassword;  // header encryption: a wrong password makes headers unreadable
            continue;
        }
        UInt32 count = 0;
        archive->GetNumberOfItems(&count);
        if (tracker.budget.expand_wrappers && depth < kMaxNestDepth && IsWrapper(handler->lower) && count == 1) {
            Variant inner_name;
            archive->GetProperty(0, kpidPath, &inner_name.value);
            std::wstring name = String(inner_name.value);
            if (name.empty()) {
                name = path.stem().wstring();
                if (handler->lower == L"gzip" && Lower(path.extension().wstring()) == L".tgz") name += L".tar";
            }
            const auto inner_ext = Extension(name);
            const bool archive_inside = handler->lower == L"split" || inner_ext == L"tar" ||
                std::any_of(Handlers().begin(), Handlers().end(), [&](const Handler& h) {
                    return !IsWrapper(h.lower) && std::find(h.extensions.begin(), h.extensions.end(), inner_ext) != h.extensions.end();
                });
            if (archive_inside && SafeRelativePath(name) && name.find(L'\\') == std::wstring::npos && name.find(L'/') == std::wstring::npos) {
                auto temp = std::make_unique<TempFolder>();
                const auto temp_dir = temp->Create({}, archive_paths::Parent(path));
                if (!tracker.CheckDisk(temp_dir.wstring(), 0, true)) return Status::LimitReached;
                const auto target = temp_dir / name;
                std::unique_ptr<SingleOut, ComRelease<SingleOut>> single(
                    new SingleOut(target.wstring(), temp_dir.wstring(), cancelled, password, tracker));
                const UInt32 index = 0;
                const HRESULT extracted = archive->Extract(&index, 1, kAskExtract, single.get());
                single->CloseStream();
                if (IsCancelled(cancelled)) return Status::Cancelled;
                if (tracker.Exceeded()) return Status::LimitReached;
                if (extracted == S_OK && single->result == kOpOk) {
                    Opened inner;
                    const auto status = OpenFile(target, cancelled, password, tracker, inner, depth + 1);
                    if (status == Status::Ok) {
                        out = std::move(inner);
                        out.nested = true;
                        out.temps.push_back(std::move(temp));
                        out.outers.push_back(std::move(archive));
                        return Status::Ok;
                    }
                    if (status == Status::Cancelled || status == Status::NeedPassword ||
                        status == Status::WrongPassword || status == Status::LimitReached) return status;
                }
            }
        }
        out.archive = std::move(archive);
        out.format = handler->name;
        return Status::Ok;
    }
    return Status::Unsupported;
}

std::string StatusText(Status status) {
    switch (status) {
    case Status::Ok: return {};
    case Status::Cancelled: return "Cancelled";
    case Status::NeedPassword: return "A password is required";
    case Status::WrongPassword: return "Wrong password";
    case Status::Unsupported: return "Not an archive 7-Zip can open";
    case Status::IoError: return "Cannot read the archive";
    case Status::LimitReached: return "Archive exceeds resource budget";
    case Status::InvalidInput: return "Invalid input";
    default: return "Archive is damaged";
    }
}

// Drops "." components ("./a/./b" -> "a\\b"). Archives written by Unix tools
// (tar, zip -r .) prefix every name with "./"; that is an ordinary relative
// path, not an unsafe one. "..", empty parts, drive and device names are left
// in place for SafeRelativePath to reject, as is a leading separator.
std::wstring DropDotComponents(const std::wstring& path) {
    std::vector<std::wstring_view> parts;
    const std::wstring_view all(path);
    size_t start = 0;
    while (true) {
        const size_t end = all.find(L'\\', start);
        const auto part = all.substr(start, end == std::wstring_view::npos ? std::wstring_view::npos : end - start);
        if (part != L".") parts.push_back(part);
        if (end == std::wstring_view::npos) break;
        start = end + 1;
    }
    if (parts.size() > 1 && parts.back().empty()) parts.pop_back();  // "dir\\"
    std::wstring out;
    out.reserve(path.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += L'\\';
        out += parts[i];
    }
    return out;
}

bool ReadEntry(IInArchive* archive, UInt32 index, Entry& entry) {
    Variant path, dir, size, packed, mtime, attrib, encrypted, posix, symlink, hardlink, copylink, anti;
    archive->GetProperty(index, kpidPath, &path.value);
    archive->GetProperty(index, kpidIsDir, &dir.value);
    archive->GetProperty(index, kpidSize, &size.value);
    archive->GetProperty(index, kpidPackSize, &packed.value);
    archive->GetProperty(index, kpidMTime, &mtime.value);
    archive->GetProperty(index, kpidAttrib, &attrib.value);
    archive->GetProperty(index, kpidEncrypted, &encrypted.value);
    archive->GetProperty(index, kpidPosixAttrib, &posix.value);
    archive->GetProperty(index, kpidSymLink, &symlink.value);
    archive->GetProperty(index, kpidHardLink, &hardlink.value);
    archive->GetProperty(index, kpidCopyLink, &copylink.value);
    archive->GetProperty(index, kpidIsAnti, &anti.value);
    entry.path = String(path.value);
    std::replace(entry.path.begin(), entry.path.end(), L'/', L'\\');
    // A bare "./" entry names the archive root itself: nothing to list or write.
    // (Nameless single streams such as .gz keep their empty path.)
    const bool named = !entry.path.empty();
    entry.path = DropDotComponents(entry.path);
    const bool root_only = named && entry.path.empty();
    entry.dir = Bool(dir.value);
    entry.size = Number(size.value);
    entry.packed = Number(packed.value);
    if (mtime.value.vt == VT_FILETIME)
        entry.modified = (uint64_t(mtime.value.filetime.dwHighDateTime) << 32) | mtime.value.filetime.dwLowDateTime;
    const uint64_t attributes = Number(attrib.value);
    entry.attributes = static_cast<uint32_t>(attributes & 0xFFFF);
    entry.encrypted = Bool(encrypted.value);
    const bool unix_link = ((attributes & 0x8000) && ((attributes >> 16) & 0170000) == 0120000) ||
                           (posix.value.vt != VT_EMPTY && (Number(posix.value) & 0170000) == 0120000);
    entry.link = unix_link || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) || symlink.value.vt == VT_BSTR ||
                 hardlink.value.vt == VT_BSTR || copylink.value.vt == VT_BSTR;
    return !Bool(anti.value) && !root_only;
}

// ---- extraction ---------------------------------------------------------------
class ItemOut final : public ISequentialOutStream, public RefCounted<ItemOut> {
    HANDLE file_;
    const Cancelled& cancelled_;
    BudgetTracker& tracker_;
    std::wstring volume_dir_;
    uint64_t& written_;
    uint64_t single_written_ = 0;
public:
    ItemOut(HANDLE file, const Cancelled& cancelled, BudgetTracker& tracker, std::wstring volume_dir, uint64_t& written)
        : file_(file), cancelled_(cancelled), tracker_(tracker), volume_dir_(std::move(volume_dir)), written_(written) {}
    ~ItemOut() override { Close(); }
    HANDLE Handle() const { return file_; }
    void Close() noexcept { if (file_ != INVALID_HANDLE_VALUE) { CloseHandle(file_); file_ = INVALID_HANDLE_VALUE; } }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != IID_IUnknown && id != kIID_SequentialOut) return E_NOINTERFACE;
        *out = static_cast<ISequentialOutStream*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE Write(const void* data, UInt32 size, UInt32* written) noexcept override {
        if (written) *written = 0;
        if (IsCancelled(cancelled_) || file_ == INVALID_HANDLE_VALUE) return E_ABORT;
        if (size == 0) return tracker_.CheckTime() ? S_OK : (Close(), E_ABORT);
        const uint64_t next_single = SaturatingAdd(single_written_, size);
        if (!tracker_.Charge(volume_dir_, next_single, size, false)) {
            Close();
            return E_ABORT;
        }
        DWORD done = 0;
        if (!WriteFile(file_, data, size, &done, nullptr) || done != size) return HRESULT_FROM_WIN32(GetLastError());
        single_written_ = next_single;
        written_ = SaturatingAdd(written_, done);
        if (written) *written = done;
        return S_OK;
    }
};

#if PULSE_HAS_RUST_ARCHIVE
uint32_t UnzipThreads();

// A small file 7-Zip decodes is collected here and, once 7-Zip calls it good,
// handed to the parallel writer of native/pulse_archive (pulse_sink_*): the
// create / write / stamp / close of each file - most of the time 7-Zip spends
// on a tree of small files, with the virus scanner looking at every close -
// runs on several threads while 7-Zip decodes on. One that grows past
// kSpillBytes (an entry whose size was not known) goes to its file directly.
class BufferOut final : public ISequentialOutStream, public RefCounted<BufferOut> {
    const Cancelled& cancelled_;
    BudgetTracker& tracker_;
    std::wstring volume_dir_;
    uint64_t& written_;
    uint64_t single_written_ = 0;
    std::wstring target_;
public:
    static constexpr size_t kSpillBytes = 8u << 20;
    std::vector<uint8_t> data;
    HANDLE file = INVALID_HANDLE_VALUE;  // spilled
    BufferOut(const Cancelled& cancelled, BudgetTracker& tracker, std::wstring volume_dir, uint64_t& written, std::wstring target)
        : cancelled_(cancelled), tracker_(tracker), volume_dir_(std::move(volume_dir)), written_(written), target_(std::move(target)) {}
    ~BufferOut() override { Close(); }
    void Close() noexcept { if (file != INVALID_HANDLE_VALUE) { CloseHandle(file); file = INVALID_HANDLE_VALUE; } }
    const std::wstring& Target() const { return target_; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != IID_IUnknown && id != kIID_SequentialOut) return E_NOINTERFACE;
        *out = static_cast<ISequentialOutStream*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE Write(const void* bytes, UInt32 size, UInt32* written) noexcept override {
        if (written) *written = 0;
        if (IsCancelled(cancelled_)) return E_ABORT;
        if (size == 0) return tracker_.CheckTime() ? S_OK : E_ABORT;
        const uint64_t next_single = SaturatingAdd(single_written_, size);
        if (!tracker_.Charge(volume_dir_, next_single, size, false)) return E_ABORT;
        try {
            if (file == INVALID_HANDLE_VALUE && data.size() + size > kSpillBytes) {
                file = CreateFileW(target_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
                DWORD done = 0;
                if (!data.empty() && (!WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &done, nullptr) || done != data.size()))
                    return HRESULT_FROM_WIN32(GetLastError());
                std::vector<uint8_t>().swap(data);
            }
            if (file != INVALID_HANDLE_VALUE) {
                DWORD done = 0;
                if (!WriteFile(file, bytes, size, &done, nullptr) || done != size) return HRESULT_FROM_WIN32(GetLastError());
            } else {
                const auto* p = static_cast<const uint8_t*>(bytes);
                data.insert(data.end(), p, p + size);
            }
        } catch (...) { return E_OUTOFMEMORY; }
        single_written_ = next_single;
        written_ = SaturatingAdd(written_, size);
        if (written) *written = size;
        return S_OK;
    }
};

#endif

class Extraction final : public IArchiveExtractCallback, public ICryptoGetTextPassword, public RefCounted<Extraction> {
    fs::path root_, current_file_;
    const std::vector<Entry>& entries_;
    const std::vector<bool>& wanted_;
    bool test_;
    const Cancelled& cancelled_;
    const Report& report_;
    PasswordState& password_;
    BudgetTracker& tracker_;
    uint64_t outer_written_ = 0;
    Progress progress_;
    std::unique_ptr<ItemOut, ComRelease<ItemOut>> out_;
    UInt32 current_ = 0;
    uint64_t written_ = 0;
    struct DirTime { fs::path path; FILETIME time; };
    std::vector<DirTime> dirs_;
#if PULSE_HAS_RUST_ARCHIVE
    static constexpr uint64_t kSinkMaxBytes = 1u << 20;  // larger files: written directly
    PulseSink* sink_ = nullptr;
    std::unique_ptr<BufferOut, ComRelease<BufferOut>> buffer_;
    uint64_t handed_files_ = 0, handed_bytes_ = 0;  // given to the writer, counted in files / written_
    // Every file path taken so far (lower case): a name that comes again, or a
    // folder over a file, fails here at once as CREATE_NEW and
    // create_directories fail when each file is written in turn - and not by
    // which writer thread happens to come first.
    std::unordered_set<std::wstring> taken_;
    bool Clashes(const fs::path& path, bool as_file) {
        if (!sink_) return false;
        const std::wstring full = Lower(path.wstring());
        if (as_file && taken_.count(full)) return true;
        const size_t root = Lower(root_.wstring()).size();
        for (size_t at = full.find(L'\\', root + 1); at != std::wstring::npos; at = full.find(L'\\', at + 1))
            if (taken_.count(full.substr(0, at))) return true;
        return !as_file && taken_.count(full) != 0;
    }
#endif
    void Notify() { try { if (report_) report_(progress_); } catch (...) {} }
    bool MakeDirs(const fs::path& path) {
        std::error_code ec;
        fs::create_directories(LongPath(path.wstring()), ec);
        return !ec || fs::is_directory(LongPath(path.wstring()));
    }
public:
    Int32 worst = kOpOk;
    bool wrong_password = false, failed = false;
    uint64_t files = 0;
    Extraction(fs::path root, const std::vector<Entry>& entries, const std::vector<bool>& wanted, bool test,
               const Cancelled& cancelled, const Report& report, PasswordState& password, BudgetTracker& tracker,
               uint64_t outer_written, uint64_t total, uint64_t items)
        : root_(std::move(root)), entries_(entries), wanted_(wanted), test_(test), cancelled_(cancelled),
          report_(report), password_(password), tracker_(tracker), outer_written_(outer_written) {
        progress_.total_bytes = total;
        progress_.total_items = items;
#if PULSE_HAS_RUST_ARCHIVE
        if (!test_ && pulse_archive_abi_version() >= 6) sink_ = pulse_sink_open(UnzipThreads(), 64);
#endif
    }
    ~Extraction() override { FinishWrites(true); }
    uint64_t Written() const { return written_; }
    // Waits for the files handed to the parallel writer (`drop`: discards the
    // queued ones); a file it could not write fails the extraction as one
    // 7-Zip's thread could not.
    void FinishWrites(bool drop) noexcept {
#if PULSE_HAS_RUST_ARCHIVE
        if (!sink_) return;
        if (drop) pulse_sink_stop(sink_);
        PulseSinkOutcome outcome{};
        if (pulse_sink_close(sink_, &outcome) != 0 && !drop) failed = true;
        sink_ = nullptr;
        // Count what reached the disk, as when each file is written in turn.
        if (outcome.files < handed_files_) files -= std::min(files, handed_files_ - outcome.files);
        if (outcome.bytes < handed_bytes_) written_ -= std::min(written_, handed_bytes_ - outcome.bytes);
#else
        (void)drop;
#endif
    }
    void CleanupIncomplete() noexcept {
#if PULSE_HAS_RUST_ARCHIVE
        if (buffer_) {
            const bool spilled = buffer_->file != INVALID_HANDLE_VALUE;
            buffer_->Close();
            if (spilled) DeleteFileW(buffer_->Target().c_str());
            buffer_.reset();
        }
#endif
        if (out_) {
            out_->Close();
            out_.reset();
        }
        if (!current_file_.empty()) {
            DeleteFileW(LongPath(current_file_.wstring()).c_str());
            current_file_.clear();
        }
    }
    void FinishDirs() {
        for (auto it = dirs_.rbegin(); it != dirs_.rend(); ++it) {
            HANDLE dir = CreateFileW(LongPath(it->path.wstring()).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (dir != INVALID_HANDLE_VALUE) { SetFileTime(dir, nullptr, nullptr, &it->time); CloseHandle(dir); }
        }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == IID_IUnknown || id == kIID_ExtractCallback || id == kIID_Progress) *out = static_cast<IArchiveExtractCallback*>(this);
        else if (id == kIID_GetTextPassword) *out = static_cast<ICryptoGetTextPassword*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE SetTotal(UInt64 total) noexcept override {
        if (total) progress_.total_bytes = total;
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCompleted(const UInt64* value) noexcept override {
        if (value) progress_.completed_bytes = std::min<uint64_t>(*value, progress_.total_bytes ? progress_.total_bytes : *value);
        Notify();
        if (IsCancelled(cancelled_) || !tracker_.CheckTime()) return E_ABORT;
        if (test_ && value && SaturatingAdd(outer_written_, *value) > tracker_.budget.max_total_bytes) {
            tracker_.Trip(LimitReason::Size);
            return E_ABORT;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStream(UInt32 index, ISequentialOutStream** out, Int32 mode) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        try {
            CleanupIncomplete();
            current_ = index;
            if (IsCancelled(cancelled_) || !tracker_.CheckTime()) return E_ABORT;
            if (index >= entries_.size() || !wanted_[index] || mode != kAskExtract) return S_OK;
            const auto& entry = entries_[index];
            progress_.current = entry.path;
            Notify();
            if (test_) return S_OK;
            if (!tracker_.CheckDisk(root_.wstring(), 0, false)) return E_ABORT;
            const fs::path path = root_ / entry.path;
#if PULSE_HAS_RUST_ARCHIVE
            if (Clashes(path, !entry.dir)) { failed = true; return E_FAIL; }
            if (sink_ && !entry.dir) taken_.insert(Lower(path.wstring()));
#endif
            if (entry.dir) {
                if (!MakeDirs(path)) { failed = true; return E_FAIL; }
                if (entry.modified) {
                    FILETIME time{static_cast<DWORD>(entry.modified), static_cast<DWORD>(entry.modified >> 32)};
                    dirs_.push_back({path, time});
                }
                return S_OK;
            }
            if (!MakeDirs(archive_paths::Parent(path))) { failed = true; return E_FAIL; }
#if PULSE_HAS_RUST_ARCHIVE
            if (sink_ && entry.size <= kSinkMaxBytes) {
                if (pulse_sink_status(sink_) != 0) { failed = true; return E_FAIL; }
                buffer_.reset(new BufferOut(cancelled_, tracker_, root_.wstring(), written_, LongPath(path.wstring())));
                buffer_->AddRef();
                buffer_->data.reserve(static_cast<size_t>(entry.size));
                *out = buffer_.get();
                return S_OK;
            }
#endif
            HANDLE file = CreateFileW(LongPath(path.wstring()).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (file == INVALID_HANDLE_VALUE) { failed = true; return HRESULT_FROM_WIN32(GetLastError()); }
            current_file_ = path;
            out_.reset(new ItemOut(file, cancelled_, tracker_, root_.wstring(), written_));
            out_->AddRef();
            *out = out_.get();
            return S_OK;
        } catch (...) { failed = true; return E_FAIL; }
    }
    HRESULT STDMETHODCALLTYPE PrepareOperation(Int32) noexcept override {
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOperationResult(Int32 result) noexcept override {
        const bool tracked = current_ < entries_.size() && wanted_[current_];
        const auto& entry = tracked ? entries_[current_] : Entry{};
#if PULSE_HAS_RUST_ARCHIVE
        if (buffer_) {
            const bool ok = result == kOpOk && !tracker_.Exceeded() && !IsCancelled(cancelled_);
            const DWORD keep = entry.attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE);
            if (buffer_->file != INVALID_HANDLE_VALUE) {  // spilled: finished here, as below
                if (ok && entry.modified) {
                    FILETIME time{static_cast<DWORD>(entry.modified), static_cast<DWORD>(entry.modified >> 32)};
                    SetFileTime(buffer_->file, nullptr, nullptr, &time);
                }
                buffer_->Close();
                if (!ok) DeleteFileW(buffer_->Target().c_str());
                else if (keep) SetFileAttributesW(buffer_->Target().c_str(), keep);
            } else if (ok) {
                if (pulse_sink_write(sink_, current_, buffer_->Target().c_str(), buffer_->data.data(), buffer_->data.size(),
                                     entry.modified, keep) != 0) {
                    written_ -= std::min<uint64_t>(written_, buffer_->data.size());
                    failed = true;
                    buffer_.reset();
                    return E_FAIL;
                }
                if (tracked && !entry.dir) ++handed_files_;
                handed_bytes_ += buffer_->data.size();
            }
            buffer_.reset();
        }
#endif
        if (out_) {
            const bool ok = result == kOpOk && !tracker_.Exceeded() && !IsCancelled(cancelled_);
            if (ok && entry.modified && out_->Handle() != INVALID_HANDLE_VALUE) {
                FILETIME time{static_cast<DWORD>(entry.modified), static_cast<DWORD>(entry.modified >> 32)};
                SetFileTime(out_->Handle(), nullptr, nullptr, &time);
            }
            out_->Close();
            out_.reset();
            if (!ok && !current_file_.empty()) {
                DeleteFileW(LongPath(current_file_.wstring()).c_str());
            } else if (ok) {
                const DWORD keep = entry.attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE);
                if (keep) SetFileAttributesW(LongPath(current_file_.wstring()).c_str(), keep);
            }
            current_file_.clear();
        }
        if (tracked) {
            if (result == kOpWrongPassword || (entry.encrypted && (result == kOpDataError || result == kOpCrcError)))
                wrong_password = true;
            if (result != kOpOk && worst == kOpOk) worst = result;
            if (!entry.dir && result == kOpOk) ++files;
            ++progress_.completed_items;
            Notify();
        }
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE CryptoGetTextPassword(BSTR* out) noexcept override {
        try { return password_.Get(out); } catch (...) { return E_FAIL; }
    }
};

// ---- creation ---------------------------------------------------------------
struct Item {
    std::wstring path, name;
    bool dir = false;
    uint64_t size = 0;
    FILETIME modified{};
    DWORD attributes = 0;
};
void Collect(const std::wstring& source, const std::wstring& name, unsigned depth, std::vector<Item>& items,
             std::set<std::wstring>& names, uint64_t& total, uint64_t& skipped, const Cancelled& cancelled) {
    if (IsCancelled(cancelled)) throw std::runtime_error("cancelled");
    if (depth > 128 || items.size() >= kMaxCreateItems) throw std::length_error("too many items");
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(LongPath(source).c_str(), GetFileExInfoStandard, &data)) throw std::runtime_error("cannot read " + Narrow(source));
    if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { ++skipped; return; }  // links and junctions are not followed
    Item item{source, name, (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
              (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow, data.ftLastWriteTime, data.dwFileAttributes};
    if (item.dir) item.size = 0;
    if (!names.insert(Lower(item.name)).second) throw std::runtime_error("two items would share the name " + Narrow(name));
    total += item.size;
    items.push_back(item);
    if (!item.dir) return;
    std::vector<std::wstring> children;
    WIN32_FIND_DATAW find{};
    HANDLE handle = FindFirstFileExW(LongPath(source + L"\\*").c_str(), FindExInfoBasic, &find, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(find.cFileName, L".") && wcscmp(find.cFileName, L"..")) children.emplace_back(find.cFileName);
    } while (FindNextFileW(handle, &find));
    FindClose(handle);
    std::sort(children.begin(), children.end());
    for (const auto& child : children)
        Collect(source + L"\\" + child, name + L"\\" + child, depth + 1, items, names, total, skipped, cancelled);
}

class ItemIn final : public ISequentialInStream, public RefCounted<ItemIn> {
    HANDLE file_;
    const Cancelled& cancelled_;
public:
    ItemIn(HANDLE file, const Cancelled& cancelled) : file_(file), cancelled_(cancelled) {}
    ~ItemIn() override { CloseHandle(file_); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != IID_IUnknown && id != kIID_SequentialIn) return E_NOINTERFACE;
        *out = static_cast<ISequentialInStream*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE Read(void* data, UInt32 size, UInt32* read) noexcept override {
        if (read) *read = 0;
        if (IsCancelled(cancelled_)) return E_ABORT;
        DWORD done = 0;
        if (!ReadFile(file_, data, std::min<UInt32>(size, 4u << 20), &done, nullptr)) return HRESULT_FROM_WIN32(GetLastError());
        if (read) *read = done;
        return S_OK;
    }
};

class Update final : public IArchiveUpdateCallback, public ICryptoGetTextPassword2, public RefCounted<Update> {
    const std::vector<Item>& items_;
    const std::wstring& password_;
    const Cancelled& cancelled_;
    const Report& report_;
    Progress progress_;
    mutable std::mutex failure_lock_;
    const std::wstring* failed_source_ = nullptr;
    DWORD failed_source_code_ = 0;
    void RecordSourceFailure(const std::wstring& path, DWORD code) noexcept {
        try {
            std::lock_guard<std::mutex> lock(failure_lock_);
            if (!failed_source_) {
                failed_source_ = &path;
                failed_source_code_ = code;
            }
        } catch (...) {}
    }
public:
    Update(const std::vector<Item>& items, const std::wstring& password, uint64_t total, const Cancelled& cancelled, const Report& report)
        : items_(items), password_(password), cancelled_(cancelled), report_(report) {
        progress_.total_bytes = total;
        progress_.total_items = items.size();
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == IID_IUnknown || id == kIID_UpdateCallback || id == kIID_Progress) *out = static_cast<IArchiveUpdateCallback*>(this);
        else if (id == kIID_GetTextPassword2) *out = static_cast<ICryptoGetTextPassword2*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE SetTotal(UInt64 total) noexcept override {
        if (total) progress_.total_bytes = total;
        return IsCancelled(cancelled_) ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCompleted(const UInt64* value) noexcept override {
        if (value) progress_.completed_bytes = std::min<uint64_t>(*value, progress_.total_bytes ? progress_.total_bytes : *value);
        try { if (report_) report_(progress_); } catch (...) {}
        return IsCancelled(cancelled_) ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetUpdateItemInfo(UInt32 index, Int32* data, Int32* props, UInt32* archive_index) noexcept override {
        if (index >= items_.size()) return E_INVALIDARG;
        if (data) *data = 1;
        if (props) *props = 1;
        if (archive_index) *archive_index = UINT32_MAX;
        return IsCancelled(cancelled_) ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetProperty(UInt32 index, PROPID id, PROPVARIANT* value) noexcept override {
        if (!value || index >= items_.size()) return E_INVALIDARG;
        PropVariantInit(value);
        const auto& item = items_[index];
        switch (id) {
        case kpidPath: value->vt = VT_BSTR; value->bstrVal = dyn::AllocBstr(item.name.c_str()); return value->bstrVal ? S_OK : E_OUTOFMEMORY;
        case kpidIsDir: value->vt = VT_BOOL; value->boolVal = item.dir ? VARIANT_TRUE : VARIANT_FALSE; break;
        case kpidSize: value->vt = VT_UI8; value->uhVal.QuadPart = item.size; break;
        case kpidMTime: value->vt = VT_FILETIME; value->filetime = item.modified; break;
        case kpidAttrib: value->vt = VT_UI4; value->ulVal = item.attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_REPARSE_POINT); break;
        case kpidIsAnti: value->vt = VT_BOOL; value->boolVal = VARIANT_FALSE; break;
        default: break;
        }
        return S_OK;
    }
    bool SourceFailure(const std::wstring*& path, DWORD& code) const noexcept {
        try {
            std::lock_guard<std::mutex> lock(failure_lock_);
            path = failed_source_;
            code = failed_source_code_;
            return failed_source_ != nullptr;
        } catch (...) { return false; }
    }
    HRESULT STDMETHODCALLTYPE GetStream(UInt32 index, ISequentialInStream** stream) noexcept override {
        if (!stream || index >= items_.size()) return E_INVALIDARG;
        *stream = nullptr;
        const auto& item = items_[index];
        progress_.current = item.name;
        if (item.dir) return S_OK;
        HANDLE file = CreateFileW(LongPath(item.path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            RecordSourceFailure(item.path, code);
            return HRESULT_FROM_WIN32(code);
        }
        try { *stream = new ItemIn(file, cancelled_); } catch (...) { CloseHandle(file); return E_OUTOFMEMORY; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOperationResult(Int32 result) noexcept override {
        ++progress_.completed_items;
        return result == kOpOk && !IsCancelled(cancelled_) ? S_OK : E_ABORT;
    }
    HRESULT STDMETHODCALLTYPE CryptoGetTextPassword2(Int32* defined, BSTR* password) noexcept override {
        if (!defined || !password) return E_POINTER;
        *defined = password_.empty() ? 0 : 1;
        *password = dyn::AllocBstr(password_.c_str());
        return *password ? S_OK : E_OUTOFMEMORY;
    }
};

struct Prop {
    std::wstring name;
    PROPVARIANT value{};
    explicit Prop(std::wstring n) : name(std::move(n)) { PropVariantInit(&value); }
    ~Prop() { dyn::ClearPropVariant(&value); }
    Prop(const Prop&) = delete;
    Prop& operator=(const Prop&) = delete;
    Prop(Prop&& other) noexcept : name(std::move(other.name)), value(other.value) { PropVariantInit(&other.value); }
    Prop& operator=(Prop&& other) noexcept {
        if (this != &other) {
            dyn::ClearPropVariant(&value);
            name = std::move(other.name);
            value = other.value;
            PropVariantInit(&other.value);
        }
        return *this;
    }
};
Prop Text(const wchar_t* name, const wchar_t* text) {
    Prop prop{name};
    prop.value.vt = VT_BSTR;
    prop.value.bstrVal = dyn::AllocBstr(text);
    return prop;
}
Prop Uint(const wchar_t* name, UInt32 number) { Prop prop{name}; prop.value.vt = VT_UI4; prop.value.ulVal = number; return prop; }
Prop Flag(const wchar_t* name, bool on) { Prop prop{name}; prop.value.vt = VT_BOOL; prop.value.boolVal = on ? VARIANT_TRUE : VARIANT_FALSE; return prop; }

std::string LoadErrorMessage() {
    return "7z.dll load failed (Win32 error " + std::to_string(dyn::LoadError()) + ")";
}

std::string ArchiveIoError(const char* operation, DWORD code) {
    return std::string(operation) + " (Win32 error " + std::to_string(code) + ")";
}

std::string Win32Suffix(DWORD code) {
    return " (Win32 error " + std::to_string(code) + ")";
}

// Read the limit actually enforced on this worker. This keeps the existing
// request format and does not let archive metadata choose the job limit.
uint64_t EncoderBudget() noexcept {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job{};
    uint64_t bytes = create_budget::kDefaultBytes;
    if (QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &job, sizeof(job), nullptr)) {
        const auto flags = job.BasicLimitInformation.LimitFlags;
        if (flags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) bytes = job.ProcessMemoryLimit;
        if (flags & JOB_OBJECT_LIMIT_JOB_MEMORY) bytes = std::min<uint64_t>(bytes, job.JobMemoryLimit);
    }
    // Enumerating a large directory may have taken a while. Recheck physical
    // headroom before allocating the LZMA2 dictionaries.
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) bytes = std::min<uint64_t>(bytes, mem.ullAvailPhys / 2);
    return bytes;
}

// One archive of `handler_name` from `items` into `target` (or volumes of it).
Status Write(const std::wstring& handler_name, const std::vector<Item>& items, uint64_t total, std::vector<Prop> props,
             const std::wstring& password, const std::wstring& target, uint64_t volume, std::vector<std::wstring>& outputs,
             std::string& error, const Cancelled& cancelled, const Report& report) {
    if (!dyn::IsLoaded()) { error = LoadErrorMessage(); return Status::IoError; }
    const Handler* handler = FindHandler(Lower(handler_name));
    if (!handler || !handler->update) { error = "7-Zip cannot write this format"; return Status::Unsupported; }
    IOutArchive* raw = nullptr;
    if (dyn::CreateObject(&handler->cls, &kIID_OutArchive, reinterpret_cast<void**>(&raw)) != S_OK || !raw) {
        error = "cannot create the archive writer";
        return Status::Unsupported;
    }
    std::unique_ptr<IOutArchive, ComRelease<IOutArchive>> archive(raw);
    if (!props.empty()) {
        ISetProperties* set_raw = nullptr;
        if (archive->QueryInterface(kIID_SetProperties, reinterpret_cast<void**>(&set_raw)) == S_OK && set_raw) {
            std::unique_ptr<ISetProperties, ComRelease<ISetProperties>> set(set_raw);
            std::vector<const wchar_t*> names;
            std::vector<PROPVARIANT> values;
            for (auto& prop : props) { names.push_back(prop.name.c_str()); values.push_back(prop.value); }
            const HRESULT accepted = set->SetProperties(names.data(), values.data(), static_cast<UInt32>(names.size()));
            if (FAILED(accepted)) { error = "the format rejected these compression options"; return Status::InvalidInput; }
        }
    }
    std::unique_ptr<Update, ComRelease<Update>> callback(new Update(items, password, total, cancelled, report));
    HRESULT updated = E_FAIL;
    bool closed = false;
    DWORD output_error = 0, flush_error = 0;
    if (volume) {
        std::unique_ptr<VolumesOut, ComRelease<VolumesOut>> out(new VolumesOut(target, volume, cancelled));
        updated = archive->UpdateItems(out.get(), static_cast<UInt32>(items.size()), callback.get());
        closed = out->Close();
        if (updated != S_OK) output_error = out->WriteError();
        if (!closed) flush_error = out->FlushError();
        outputs.insert(outputs.end(), out->names.begin(), out->names.end());
    } else {
        HANDLE file = CreateFileW(LongPath(target).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            error = ArchiveIoError("CreateFileW(archive, CREATE_NEW)", GetLastError());
            return Status::IoError;
        }
        std::unique_ptr<FileOut, ComRelease<FileOut>> out(new FileOut(file, cancelled));
        updated = archive->UpdateItems(out.get(), static_cast<UInt32>(items.size()), callback.get());
        closed = out->Close();
        if (updated != S_OK) output_error = out->WriteError();
        if (!closed) flush_error = out->FlushError();
        outputs.push_back(target);
    }
    if (IsCancelled(cancelled)) return Status::Cancelled;
    if (updated != S_OK) {
        char detail[96]{};
        std::snprintf(detail, sizeof(detail), "7-Zip UpdateItems (HRESULT 0x%08lX)", static_cast<unsigned long>(updated));
        error = detail;
        const std::wstring* failed_source = nullptr;
        DWORD source_code = 0;
        if (callback->SourceFailure(failed_source, source_code) && failed_source)
            error += " cannot read " + Narrow(*failed_source) + Win32Suffix(source_code);
        else if (output_error)
            error += " cannot write " + Narrow(target) + Win32Suffix(output_error);
        if (updated == E_OUTOFMEMORY || updated == HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY) ||
            updated == HRESULT_FROM_WIN32(ERROR_COMMITMENT_LIMIT)) return Status::WorkerMemoryLimit;
        return Status::IoError;
    }
    if (!closed) {
        error = flush_error ? ArchiveIoError("FlushFileBuffers(archive)", flush_error) : "FlushFileBuffers(archive) failed";
        return Status::IoError;
    }
    return Status::Ok;
}

// CRC-32 (IEEE).
uint32_t Crc32(uint32_t crc, const uint8_t* data, size_t size) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (size_t i = 0; i < size; ++i) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
std::string Hex(const uint8_t* data, size_t size) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) { out += digits[data[i] >> 4]; out += digits[data[i] & 15]; }
    return out;
}
struct Hasher {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    ULONG length = 0;
    explicit Hasher(const wchar_t* id) {
        if (BCryptOpenAlgorithmProvider(&algorithm, id, nullptr, 0) != 0) { algorithm = nullptr; return; }
        ULONG got = 0;
        BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&length), sizeof(length), &got, 0);
        if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) != 0) hash = nullptr;
    }
    ~Hasher() { if (hash) BCryptDestroyHash(hash); if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); }
    void Add(const uint8_t* data, ULONG size) { if (hash) BCryptHashData(hash, const_cast<PUCHAR>(data), size, 0); }
    std::string Finish() {
        if (!hash || !length || length > 64) return {};
        uint8_t digest[64]{};
        return BCryptFinishHash(hash, digest, length, 0) == 0 ? Hex(digest, length) : std::string{};
    }
};
} // namespace

bool SafeRelativePath(const std::wstring& path) {
    if (path.empty() || path.size() > 32000 || path.front() == L'\\' || path.front() == L'/' ||
        (path.size() > 1 && path[1] == L':')) return false;
    size_t start = 0;
    while (start <= path.size()) {
        const auto end = path.find_first_of(L"\\/", start);
        auto part = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
        if (part.empty() || part == L"." || part == L".." || part.back() == L'.' || part.back() == L' ') return false;
        for (wchar_t c : part) if (c < 32 || std::wstring_view(L":*?\"<>|").find(c) != std::wstring_view::npos) return false;
        auto stem = part.substr(0, part.find(L'.'));
        for (auto& c : stem) c = static_cast<wchar_t>(towupper(c));
        if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
            (stem.size() == 4 && (stem.rfind(L"COM", 0) == 0 || stem.rfind(L"LPT", 0) == 0) && iswdigit(stem[3]))) return false;
        if (end == std::wstring::npos) return true;
        start = end + 1;
    }
    return false;
}

std::vector<std::wstring> SupportedFormats() {
    std::vector<std::wstring> lines;
    for (const auto& handler : Handlers()) {
        std::wstring line = handler.name + L":";
        for (const auto& ext : handler.extensions) line += L" " + ext;
        if (handler.update) line += L" (+)";
        lines.push_back(line);
    }
    return lines;
}

std::vector<std::string> ArchiveExtensions() {
    return {".7z", ".zip", ".rar", ".tar", ".gz", ".tgz", ".xz", ".txz", ".bz2", ".tbz2", ".tbz", ".lzma", ".z",
            ".iso", ".cab", ".wim", ".arj", ".lzh", ".lha", ".cpio", ".rpm", ".deb", ".001", ".zipx", ".jar",
            ".apk", ".msi", ".vhd", ".vhdx", ".dmg", ".udf", ".squashfs"};
}

Listing List(const std::wstring& path, const Cancelled& cancelled, const AskPassword& ask,
             size_t max_entries, const Budget& budget) {
    Listing result;
    if (!dyn::IsLoaded()) {
        result.status = Status::IoError;
        result.error = LoadErrorMessage();
        return result;
    }
    try {
        BudgetTracker tracker(budget);
        if (!tracker.CheckTime()) {
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }
        PasswordState password;
        password.ask = &ask;
        Opened opened;
        result.status = OpenFile(path, cancelled, password, tracker, opened, 0);
        if (result.status != Status::Ok) {
            result.error = result.status == Status::LimitReached ? tracker.ErrorMessage() : StatusText(result.status);
            return result;
        }
        result.format = opened.format;
        result.nested = opened.nested;
        UInt32 count = 0;
        opened.archive->GetNumberOfItems(&count);
        result.entries.reserve(std::min<size_t>({static_cast<size_t>(count), max_entries, budget.max_entries, 4096u}));
        uint64_t path_bytes = 0;
        for (UInt32 i = 0; i < count; ++i) {
            if (IsCancelled(cancelled)) { result.status = Status::Cancelled; result.error = StatusText(result.status); return result; }
            if (!tracker.CheckTime()) { result.status = Status::LimitReached; result.error = tracker.ErrorMessage(); return result; }
            if (result.entries.size() >= max_entries) { result.truncated = true; break; }
            if (i >= budget.max_entries || result.entries.size() >= budget.max_entries) {
                tracker.Trip(LimitReason::Entries);
                result.status = Status::LimitReached;
                result.error = tracker.ErrorMessage();
                return result;
            }
            Entry entry;
            if (ReadEntry(opened.archive.get(), i, entry)) {
                path_bytes = SaturatingAdd(path_bytes, static_cast<uint64_t>(entry.path.size()) * sizeof(wchar_t));
                if (path_bytes > budget.max_path_bytes) {
                    tracker.Trip(LimitReason::Paths);
                    result.status = Status::LimitReached;
                    result.error = tracker.ErrorMessage();
                    return result;
                }
                result.entries.push_back(std::move(entry));
            }
        }
        result.status = Status::Ok;
    } catch (const std::exception& error) { result.status = Status::InvalidArchive; result.error = error.what(); }
    return result;
}

namespace {
// Archive-relative keys: '\\' separators, no leading "./" or separators, no trailing separator.
std::wstring SelectionKey(std::wstring_view raw) {
    std::wstring out(raw);
    std::replace(out.begin(), out.end(), L'/', L'\\');
    while (out.size() >= 2 && out[0] == L'.' && out[1] == L'\\') out.erase(0, 2);
    while (!out.empty() && out.front() == L'\\') out.erase(out.begin());
    while (!out.empty() && out.back() == L'\\') out.pop_back();
    return out;
}
// `key` is `prefix` itself or inside it (case-insensitive, as Windows names are).
bool UnderOrSame(const std::wstring& key, const std::wstring& prefix) noexcept {
    if (prefix.empty()) return true;
    if (key.size() < prefix.size()) return false;
    if (CompareStringOrdinal(key.c_str(), static_cast<int>(prefix.size()), prefix.c_str(),
                             static_cast<int>(prefix.size()), TRUE) != CSTR_EQUAL) return false;
    return key.size() == prefix.size() || key[prefix.size()] == L'\\';
}
struct Selection {
    std::vector<std::wstring> entries;
    std::wstring base;
};

#if PULSE_HAS_RUST_ARCHIVE
// ---- ZIP through native/pulse_archive -------------------------------------
// Extracting a ZIP whose members are all stored or deflate and unencrypted
// goes to the Rust reader: members inflated on several cores, each straight
// into its file. Names, times, attributes, links, budgets and errors follow
// what 7-Zip does below; anything else - other formats, passwords, other
// methods, test runs - is 7-Zip's, and so is any archive the reader finds
// damaged or cannot write (the folder is cleared and 7-Zip starts over, so
// its verdict and messages stand).
static_assert(sizeof(PulseUnzipEntry) == 56 && sizeof(PulseUnzipJob) == 24 && sizeof(PulseUnzipOutcome) == 32,
              "shared with native/pulse_archive");

struct UnzipProgress {
    std::atomic<uint64_t> bytes{0}, files{0};
};
static_assert(sizeof(UnzipProgress) == 16 && sizeof(std::atomic<bool>) == 1, "read by native/pulse_archive");

uint32_t UnzipThreads() {
    // Eight workers were as fast as twenty on an SSD with half the memory.
    const unsigned cores = std::thread::hardware_concurrency();
    return std::clamp(cores ? cores : 4u, 1u, 8u);
}

// 7-Zip's reading of a ZIP name: UTF-8 when flagged (or from the Info-ZIP
// Unicode path field); from Unix hosts UTF-8; otherwise the OEM code page for
// FAT, Unix and NTFS hosts and the ANSI one for the rest. One difference on
// purpose: a Unix-made name that is not valid UTF-8 (GBK from an old Linux
// box) is read in the OEM code page, where 7-Zip escapes each odd byte into
// an unreadable private-use character.
std::wstring ZipName(const PulseUnzipEntry& e) {
    if (!e.name_len) return {};
    const char* bytes = reinterpret_cast<const char*>(e.name);
    const int len = static_cast<int>(e.name_len);
    const auto decode = [&](UINT cp, DWORD flags) {
        const int n = MultiByteToWideChar(cp, flags, bytes, len, nullptr, 0);
        std::wstring out(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
        if (n > 0) MultiByteToWideChar(cp, flags, bytes, len, out.data(), n);
        return out;
    };
    if (e.flags & PULSE_UNZIP_UTF8) return decode(CP_UTF8, 0);
    const unsigned host = e.made_by >> 8;
    if (host == 3) {
        auto utf8 = decode(CP_UTF8, MB_ERR_INVALID_CHARS);
        if (!utf8.empty()) return utf8;
    }
    return decode(host == 0 || host == 3 || host == 11 ? CP_OEMCP : CP_ACP, 0);
}

// 7-Zip's CItem::IsDir: a trailing '/', a trailing '\\' on an empty entry
// from a Windows-like host, or the folder bit of the host's attributes.
bool ZipIsDir(const PulseUnzipEntry& e) {
    if (!e.name_len) return false;
    const unsigned host = e.made_by >> 8;
    const uint8_t last = e.name[e.name_len - 1];
    if (last == '/') return true;
    if (last == '\\' && e.size == 0 && e.compressed == 0 && (host == 0 || host == 6 || host == 11 || host == 14)) return true;
    if (host == 0 || host == 6 || host == 11 || host == 14) return (e.external_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (host == 3) return ((e.external_attrs >> 16) & 0170000) == 0040000;
    return false;
}

// 7-Zip's kpidAttrib for a ZIP entry: DOS attributes from FAT/NTFS hosts,
// the Unix mode (high half, with 0x8000) from Unix ones.
uint32_t ZipAttributes(const PulseUnzipEntry& e) {
    const unsigned host = e.made_by >> 8;
    uint32_t attributes = 0;
    if (host == 0 || host == 11) attributes = e.external_attrs;
    else if (host == 3) attributes = (e.external_attrs & 0xFFFF0000u) | 0x8000u;
    if (ZipIsDir(e)) attributes |= FILE_ATTRIBUTE_DIRECTORY;
    return attributes;
}

// The NTFS or Unix time field, else the MS-DOS stamp taken as local time as
// 7-Zip takes it (LocalFileTimeToFileTime: today's offset).
uint64_t ZipModified(const PulseUnzipEntry& e) {
    if (e.filetime) return e.filetime;
    FILETIME local{}, utc{};
    if (!DosDateTimeToFileTime(static_cast<WORD>(e.dos_datetime >> 16), static_cast<WORD>(e.dos_datetime & 0xFFFF), &local) ||
        !LocalFileTimeToFileTime(&local, &utc))
        return 0;
    return (static_cast<uint64_t>(utc.dwHighDateTime) << 32) | utc.dwLowDateTime;
}

std::optional<ExtractResult> ExtractZipRust(const std::wstring& path, const std::wstring& destination,
                                            const Selection* selection, const Cancelled& cancelled,
                                            const Report& report, const Budget& budget) {
    if (pulse_archive_abi_version() < 4) return std::nullopt;
    PulseUnzip* zip = nullptr;
    if (pulse_unzip_open(LongPath(path).c_str(), &zip) != 0 || !zip) return std::nullopt;
    struct Closer { PulseUnzip* z; ~Closer() { pulse_unzip_close(z); } } closer{zip};

    ExtractResult result;
    const auto limit = [&](LimitReason reason) {
        BudgetTracker tracker(budget);
        tracker.Trip(reason);
        result.status = Status::LimitReached;
        result.error = tracker.ErrorMessage();
        return result;
    };
    const size_t count = pulse_unzip_count(zip);
    if (count > budget.max_entries) return limit(LimitReason::Entries);
    struct Planned {
        size_t index;
        Entry entry;
    };
    std::vector<Planned> plan;
    uint64_t total = 0, path_bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        if (IsCancelled(cancelled)) { result.status = Status::Cancelled; result.error = StatusText(result.status); return result; }
        PulseUnzipEntry raw{};
        if (pulse_unzip_entry(zip, i, &raw) != 0) return std::nullopt;
        Entry entry;
        entry.path = ZipName(raw);
        if (entry.path.empty()) return std::nullopt;  // undecodable: 7-Zip's call
        // 7-Zip keeps a backslash in a Unix-made name as a character (a stand-in for it).
        if ((raw.made_by >> 8) == 3 && entry.path.find(L'\\') != std::wstring::npos) return std::nullopt;
        std::replace(entry.path.begin(), entry.path.end(), L'/', L'\\');
        entry.path = DropDotComponents(entry.path);
        if (entry.path.empty()) continue;  // "./": the root itself
        entry.dir = ZipIsDir(raw);
        // The reader refuses to write what it takes for a folder; where it
        // and 7-Zip disagree (odd hosts and attributes) 7-Zip extracts.
        if (entry.dir != ((raw.flags & PULSE_UNZIP_DIR) != 0)) return std::nullopt;
        entry.size = raw.size;
        entry.packed = raw.compressed;
        entry.modified = ZipModified(raw);
        const uint32_t attributes = ZipAttributes(raw);
        entry.attributes = attributes & 0xFFFF;
        entry.encrypted = (raw.flags & PULSE_UNZIP_ENCRYPTED) != 0;
        entry.link = ((attributes & 0x8000) && ((attributes >> 16) & 0170000) == 0120000) ||
                     (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
        if (selection) {
            const bool picked = std::any_of(selection->entries.begin(), selection->entries.end(),
                [&](const std::wstring& item) { return UnderOrSame(entry.path, item); });
            const auto& base = selection->base;
            if (!picked || !UnderOrSame(entry.path, base) || (!base.empty() && entry.path.size() <= base.size())) continue;
            if (!base.empty()) entry.path.erase(0, base.size() + 1);
        }
        path_bytes = SaturatingAdd(path_bytes, static_cast<uint64_t>(entry.path.size()) * sizeof(wchar_t));
        if (path_bytes > budget.max_path_bytes) return limit(LimitReason::Paths);
        if (entry.link) { ++result.skipped_links; continue; }
        if (!SafeRelativePath(entry.path)) {
            result.status = Status::InvalidArchive;
            result.error = "The archive contains an unsafe path: " + Narrow(entry.path);
            return result;
        }
        if (!entry.dir) {
            if (!(raw.flags & PULSE_UNZIP_SUPPORTED)) return std::nullopt;  // password, bzip2, LZMA ...: 7-Zip
            if (entry.size > budget.max_single_bytes) return limit(LimitReason::Size);
            total = SaturatingAdd(total, entry.size);
            if (total > budget.max_total_bytes) return limit(LimitReason::Size);
        }
        plan.push_back({i, std::move(entry)});
    }
    if (!plan::CheckTargets(plan, [](const Planned& item, size_t) { return &item.entry; }, cancelled, result, Narrow))
        return result;
    std::error_code ec;
    if (!fs::is_directory(destination, ec) || !fs::is_empty(destination, ec)) {
        result.status = Status::InvalidInput;
        result.error = "Destination must be an existing empty folder";
        return result;
    }
    {
        BudgetTracker tracker(budget);
        if (!tracker.CheckDisk(destination, total, true)) {
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }
    }

    // From here on files are written: whatever goes wrong leaves the folder
    // empty again for 7-Zip.
    try {
        const fs::path root(destination);
        std::unordered_set<std::wstring> made;
        const auto make_dirs = [&](const fs::path& dir) {
            if (!made.insert(Lower(dir.wstring())).second) return true;
            std::error_code mk;
            fs::create_directories(LongPath(dir.wstring()), mk);
            return !mk || fs::is_directory(LongPath(dir.wstring()));
        };
        struct DirTime { fs::path path; FILETIME time; };
        std::vector<DirTime> dir_times;
        std::vector<std::wstring> targets;
        std::vector<PulseUnzipJob> jobs;
        std::vector<uint32_t> keep;  // attributes to set once a file is written
        Progress progress;
        progress.total_bytes = total;
        for (const Planned& p : plan) {
            const fs::path target = root / p.entry.path;
            if (p.entry.dir) {
                if (!make_dirs(target)) {
                    ClearDirectoryContents(destination);
                    return std::nullopt;
                }
                if (p.entry.modified)
                    dir_times.push_back({target, {static_cast<DWORD>(p.entry.modified), static_cast<DWORD>(p.entry.modified >> 32)}});
                continue;
            }
            if (!make_dirs(archive_paths::Parent(target))) {
                ClearDirectoryContents(destination);
                return std::nullopt;
            }
            targets.push_back(LongPath(target.wstring()));
            jobs.push_back({p.index, nullptr, p.entry.modified});
            keep.push_back(p.entry.attributes &
                           (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE));
        }
        for (size_t j = 0; j < jobs.size(); ++j) jobs[j].target = targets[j].c_str();
        progress.total_items = plan.size();

        // The workers run on their own thread; this one reports progress and
        // passes cancellation on.
        std::atomic<bool> stop{false};
        UnzipProgress live;
        PulseUnzipOutcome outcome{};
        std::mutex lock;
        std::condition_variable finished_cv;
        bool finished = false;
        struct Joiner {
            std::thread t;
            std::atomic<bool>& stop;
            ~Joiner() { if (t.joinable()) { stop.store(true); t.join(); } }
        } runner{{}, stop};
        runner.t = std::thread([&] {
            pulse_unzip_extract(zip, jobs.data(), jobs.size(), UnzipThreads(), &stop, &live, &outcome);
            std::lock_guard guard(lock);
            finished = true;
            finished_cv.notify_all();
        });
        const uint64_t dirs = plan.size() - jobs.size();
        // Cancellation is looked at every 25 ms, progress reported every 100.
        for (unsigned tick = 0;; ++tick) {
            if (tick % 4 == 0) {
                progress.completed_bytes = std::min(live.bytes.load(std::memory_order_relaxed), total);
                progress.completed_items = dirs + live.files.load(std::memory_order_relaxed);
                try { if (report) report(progress); } catch (...) {}
            }
            if (IsCancelled(cancelled)) stop.store(true);
            std::unique_lock guard(lock);
            if (finished_cv.wait_for(guard, std::chrono::milliseconds(25), [&] { return finished; })) break;
        }
        runner.t.join();
        if (outcome.status != 0) {
            ClearDirectoryContents(destination);
            if (outcome.kind == PULSE_UNZIP_FAIL_CANCELLED || IsCancelled(cancelled)) {
                result.status = Status::Cancelled;
                result.error = "Cancelled";
                return result;
            }
            // Damaged, a name taken twice, a disk that fills up: 7-Zip starts
            // over in the emptied folder, so its result and message stand.
            return std::nullopt;
        }
        for (size_t j = 0; j < jobs.size(); ++j)
            if (keep[j]) SetFileAttributesW(targets[j].c_str(), keep[j]);
        for (auto it = dir_times.rbegin(); it != dir_times.rend(); ++it) {
            HANDLE dir = CreateFileW(LongPath(it->path.wstring()).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (dir != INVALID_HANDLE_VALUE) { SetFileTime(dir, nullptr, nullptr, &it->time); CloseHandle(dir); }
        }
        progress.completed_bytes = total;
        progress.completed_items = progress.total_items;
        try { if (report) report(progress); } catch (...) {}
        result.files = outcome.files;
        result.bytes = outcome.bytes;
        result.status = Status::Ok;
        return result;
    } catch (...) {
        ClearDirectoryContents(destination);
        return std::nullopt;
    }
}

// ---- tar and tar.gz through native/pulse_archive ---------------------------
// A .tar, or a .tgz / .tar.gz that 7-Zip would open through its gzip wrapper
// into the tar inside, goes to the Rust reader: one pass over the archive
// (inflated on the way, no temporary .tar), files written by several threads.
// The reader shows each entry here first and this side decides as 7-Zip's
// extraction does: links skipped and counted, folders made here, names, times
// and selection as ReadEntry and ExtractFiltered take them (tar items carry no
// Windows attributes). Whatever is not plainly fine - a name that is not
// UTF-8, an unsafe path, a budget reached, an odd entry type, damage, a
// failed write - stops the reader, empties the folder and leaves the archive
// to 7-Zip, so its verdict and messages stand.
static_assert(sizeof(PulseTarEntry) == 64 && sizeof(PulseTarAction) == 24 && sizeof(PulseTarOutcome) == 40,
              "shared with native/pulse_archive");

struct TarProgress {
    std::atomic<uint64_t> input{0}, bytes{0}, files{0};
};
static_assert(sizeof(TarProgress) == 24, "read by native/pulse_archive");

// Whether 7-Zip would extract `path` as a tar: by name a .tar holding a tar
// (not gzip data), or a gzip file whose one item, named in the gzip header
// or after the file (".tgz" adding ".tar"), is a .tar it opens when wrappers
// are expanded. Returns false for everything else.
bool RustTarCandidate(const std::wstring& path, const Budget& budget) {
    const auto name = fs::path(path).filename().wstring();
    const auto ext = Extension(name);
    if (ext != L"tar" && ext != L"tgz" && ext != L"gz") return false;
    HANDLE file = CreateFileW(LongPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    uint8_t head[1024]{};
    DWORD got = 0;
    const BOOL read = ReadFile(file, head, sizeof(head), &got, nullptr);
    CloseHandle(file);
    if (!read || got < 18) return false;
    const bool gzip = head[0] == 0x1F && head[1] == 0x8B && head[2] == 8;
    if (ext == L"tar") return !gzip && got >= 512;
    if (!gzip || !budget.expand_wrappers) return false;
    // RFC 1952: FEXTRA, then FNAME (Latin-1 by the RFC, read by 7-Zip in the ANSI code page).
    const uint8_t flags = head[3];
    if (flags & 0xE0) return false;
    size_t at = 10;
    if (flags & 4) {
        if (at + 2 > got) return false;
        at += 2 + (head[at] | head[at + 1] << 8);
    }
    std::wstring inner;
    if (flags & 8) {
        size_t end = at;
        while (end < got && head[end]) ++end;
        if (end >= got) return false;  // a name too long to look at: 7-Zip's
        const int len = static_cast<int>(end - at);
        const int n = len ? MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(head + at), len, nullptr, 0) : 0;
        inner.assign(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
        if (n > 0) MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(head + at), len, inner.data(), n);
    }
    if (inner.empty()) {
        inner = fs::path(path).stem().wstring();
        if (ext == L"tgz") inner += L".tar";
    }
    return Extension(inner) == L"tar" && SafeRelativePath(inner) && inner.find_first_of(L"\\/") == std::wstring::npos;
}

struct TarPlan {
    fs::path root;
    const Selection* selection;
    const Budget& budget;
    ExtractResult& result;
    std::unordered_set<std::wstring> made;
    struct DirTime { fs::path path; FILETIME time; };
    std::vector<DirTime> dir_times;
    std::wstring target;  // the file being handed over; lives until the next entry
    uint64_t entries = 0, path_bytes = 0, total = 0;
    bool MakeDirs(const fs::path& dir) {
        if (!made.insert(Lower(dir.wstring())).second) return true;
        std::error_code mk;
        fs::create_directories(LongPath(dir.wstring()), mk);
        return !mk || fs::is_directory(LongPath(dir.wstring()));
    }
};

constexpr uint32_t kTarHandOver = 0x20000001;  // stop status: 7-Zip takes the archive

uint32_t TarVisit(void* raw, const PulseTarEntry* e, PulseTarAction* action) noexcept {
    auto& plan = *static_cast<TarPlan*>(raw);
    const auto hand_over = [&] { action->stop_status = kTarHandOver; return static_cast<uint32_t>(PULSE_TAR_STOP); };
    try {
        if (++plan.entries > plan.budget.max_entries) return hand_over();
        // 7-Zip reads tar names as UTF-8 only when every name in the archive is.
        if (!e->name_len) return hand_over();
        const char* bytes = reinterpret_cast<const char*>(e->name);
        const int len = static_cast<int>(e->name_len);
        const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, len, nullptr, 0);
        if (n <= 0) return hand_over();
        std::wstring path(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, len, path.data(), n);
        if (path.find(L'\\') != std::wstring::npos || path.find(L'\0') != std::wstring::npos) return hand_over();
        std::replace(path.begin(), path.end(), L'/', L'\\');
        path = DropDotComponents(path);
        if (path.empty()) return PULSE_TAR_SKIP;  // "./": the root itself
        const bool dir = (e->flags & PULSE_TAR_DIR) != 0;
        const bool link = e->typeflag == '1' || e->typeflag == '2';
        if (!link && e->typeflag != '0' && e->typeflag != 0 && e->typeflag != '7' && e->typeflag != '5') return hand_over();
        if (const Selection* selection = plan.selection) {
            const bool picked = std::any_of(selection->entries.begin(), selection->entries.end(),
                [&](const std::wstring& item) { return UnderOrSame(path, item); });
            const auto& base = selection->base;
            if (!picked || !UnderOrSame(path, base) || (!base.empty() && path.size() <= base.size())) return PULSE_TAR_SKIP;
            if (!base.empty()) path.erase(0, base.size() + 1);
        }
        plan.path_bytes = SaturatingAdd(plan.path_bytes, static_cast<uint64_t>(path.size()) * sizeof(wchar_t));
        if (plan.path_bytes > plan.budget.max_path_bytes) return hand_over();
        if (link) { ++plan.result.skipped_links; return PULSE_TAR_SKIP; }
        if (!SafeRelativePath(path)) return hand_over();
        const fs::path target = plan.root / path;
        // 7-Zip stamps every entry with its header time, 0 (1970) included.
        uint64_t filetime = 0;
        if (e->mtime > -11644473600ll && e->mtime < 900000000000ll)
            filetime = static_cast<uint64_t>(e->mtime + 11644473600ll) * 10000000ull + e->mtime_ns / 100;
        if (dir) {
            if (!plan.MakeDirs(target)) return hand_over();
            if (filetime) plan.dir_times.push_back({target, {static_cast<DWORD>(filetime), static_cast<DWORD>(filetime >> 32)}});
            return PULSE_TAR_SKIP;
        }
        if (e->size > plan.budget.max_single_bytes) return hand_over();
        plan.total = SaturatingAdd(plan.total, e->size);
        if (plan.total > plan.budget.max_total_bytes) return hand_over();
        if (!plan.MakeDirs(archive_paths::Parent(target))) return hand_over();
        plan.target = LongPath(target.wstring());
        action->target = plan.target.c_str();
        action->filetime = filetime;
        action->attributes = 0;
        return PULSE_TAR_WRITE;
    } catch (...) {
        return hand_over();
    }
}

std::optional<ExtractResult> ExtractTarRust(const std::wstring& path, const std::wstring& destination,
                                            const Selection* selection, const Cancelled& cancelled,
                                            const Report& report, const Budget& budget) {
    if (pulse_archive_abi_version() < 6) return std::nullopt;
    std::error_code ec;
    if (!fs::is_directory(destination, ec) || !fs::is_empty(destination, ec)) return std::nullopt;
    {
        BudgetTracker tracker(budget);
        if (!tracker.CheckDisk(destination, 0, true)) return std::nullopt;
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(LongPath(path).c_str(), GetFileExInfoStandard, &data)) return std::nullopt;
    const uint64_t archive_size = (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;

    ExtractResult result;
    TarPlan plan{fs::path(destination), selection, budget, result};
    // The reader runs on its own thread (entries come to TarVisit there); this
    // one reports progress and passes cancellation on.
    std::atomic<bool> stop{false};
    TarProgress live;
    PulseTarOutcome outcome{};
    std::mutex lock;
    std::condition_variable finished_cv;
    bool finished = false;
    {
        struct Joiner {
            std::thread t;
            std::atomic<bool>& stop;
            ~Joiner() { if (t.joinable()) { stop.store(true); t.join(); } }
        } runner{{}, stop};
        const std::wstring long_path = LongPath(path);
        runner.t = std::thread([&] {
            pulse_tar_extract(long_path.c_str(), UnzipThreads(), &stop, &live, TarVisit, &plan, &outcome);
            std::lock_guard guard(lock);
            finished = true;
            finished_cv.notify_all();
        });
        Progress progress;
        progress.total_bytes = archive_size;
        for (unsigned tick = 0;; ++tick) {
            if (tick % 4 == 0) {
                progress.completed_bytes = std::min(live.input.load(std::memory_order_relaxed), archive_size);
                progress.completed_items = progress.total_items = live.files.load(std::memory_order_relaxed);
                try { if (report) report(progress); } catch (...) {}
            }
            if (IsCancelled(cancelled)) stop.store(true);
            std::unique_lock guard(lock);
            if (finished_cv.wait_for(guard, std::chrono::milliseconds(25), [&] { return finished; })) break;
        }
        runner.t.join();
    }
    if (outcome.status != 0) {
        ClearDirectoryContents(destination);
        if (outcome.kind == PULSE_TAR_FAIL_CANCELLED || IsCancelled(cancelled)) {
            ExtractResult cancelled_result;
            cancelled_result.status = Status::Cancelled;
            cancelled_result.error = "Cancelled";
            return cancelled_result;
        }
        return std::nullopt;  // damaged, unsupported, a refusal or a failed write: 7-Zip starts over
    }
    for (auto it = plan.dir_times.rbegin(); it != plan.dir_times.rend(); ++it) {
        HANDLE dir = CreateFileW(LongPath(it->path.wstring()).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (dir != INVALID_HANDLE_VALUE) { SetFileTime(dir, nullptr, nullptr, &it->time); CloseHandle(dir); }
    }
    Progress done;
    done.total_bytes = done.completed_bytes = archive_size;
    done.total_items = done.completed_items = outcome.files;
    try { if (report) report(done); } catch (...) {}
    result.files = outcome.files;
    result.bytes = outcome.bytes;
    result.status = Status::Ok;
    return result;
}
#endif

ExtractResult ExtractFiltered(const std::wstring& path, const std::wstring& destination, bool test_only,
                              const Selection* selection, const Cancelled& cancelled, const Report& report,
                              const AskPassword& ask, const Budget& budget) {
    ExtractResult result;
    if (IsCancelled(cancelled)) {
        result.status = Status::Cancelled;
        return result;
    }
    if (const auto missing = plan::MissingPart(LongPath(path), [&] { return IsCancelled(cancelled); }); !missing.empty()) {
        result.status = Status::InvalidInput;
        result.error = "Missing archive volume: " + Narrow(missing);
        return result;
    }
#if PULSE_HAS_RUST_ARCHIVE
    if (!test_only && budget.max_duration_ms == 0 && !budget.zip_code_page) {
        try {
            if (RustTarCandidate(path, budget)) {
                if (auto rust = ExtractTarRust(path, destination, selection, cancelled, report, budget)) return std::move(*rust);
            } else if (auto rust = ExtractZipRust(path, destination, selection, cancelled, report, budget)) {
                return std::move(*rust);
            }
        } catch (...) {
            // Before anything was written (afterwards the Rust paths empty the
            // folder themselves): 7-Zip below takes the archive.
        }
    }
#endif
    if (!dyn::IsLoaded()) {
        result.status = Status::IoError;
        result.error = LoadErrorMessage();
        return result;
    }
    try {
        BudgetTracker tracker(budget);
        if (!tracker.CheckTime()) {
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }
        PasswordState password;
        password.ask = &ask;
        Opened opened;
        const auto status = OpenFile(path, cancelled, password, tracker, opened, 0);
        if (status != Status::Ok) {
            result.status = status;
            result.error = status == Status::LimitReached ? tracker.ErrorMessage() : StatusText(status);
            return result;
        }
        UInt32 count = 0;
        opened.archive->GetNumberOfItems(&count);
        if (count > budget.max_entries) {
            tracker.Trip(LimitReason::Entries);
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }
        const size_t initial_cap = std::min<size_t>(count, 4096u);
        std::vector<Entry> entries;
        entries.reserve(initial_cap);
        std::vector<bool> wanted;
        wanted.reserve(initial_cap);
        uint64_t total = 0, items = 0, path_bytes = 0;
        for (UInt32 i = 0; i < count; ++i) {
            if (IsCancelled(cancelled)) { result.status = Status::Cancelled; result.error = StatusText(result.status); return result; }
            if (!tracker.CheckTime()) { result.status = Status::LimitReached; result.error = tracker.ErrorMessage(); return result; }
            Entry entry;
            if (!ReadEntry(opened.archive.get(), i, entry)) {
                entries.push_back(std::move(entry));
                wanted.push_back(false);
                continue;
            }
            if (entry.path.empty()) entry.path = fs::path(path).stem().wstring();  // nameless single streams
            if (selection) {
                // Not picked, or the base folder itself: skipped. Picked: written relative to the base.
                const bool picked = std::any_of(selection->entries.begin(), selection->entries.end(),
                    [&](const std::wstring& item) { return UnderOrSame(entry.path, item); });
                const auto& base = selection->base;
                if (!picked || !UnderOrSame(entry.path, base) || (!base.empty() && entry.path.size() <= base.size())) {
                    entries.push_back(std::move(entry));
                    wanted.push_back(false);
                    continue;
                }
                if (!base.empty()) entry.path.erase(0, base.size() + 1);
            }
            path_bytes = SaturatingAdd(path_bytes, static_cast<uint64_t>(entry.path.size()) * sizeof(wchar_t));
            if (path_bytes > budget.max_path_bytes) {
                tracker.Trip(LimitReason::Paths);
                result.status = Status::LimitReached;
                result.error = tracker.ErrorMessage();
                return result;
            }
            if (entry.link) {
                ++result.skipped_links;
                entries.push_back(std::move(entry));
                wanted.push_back(false);
                continue;
            }
            if (!SafeRelativePath(entry.path)) {
                result.status = Status::InvalidArchive;
                result.error = "The archive contains an unsafe path: " + Narrow(entry.path);
                return result;
            }
            if (!entry.dir) {
                total = SaturatingAdd(total, entry.size);
                if (!test_only && (entry.size > budget.max_single_bytes || total > budget.max_total_bytes)) {
                    tracker.Trip(LimitReason::Size);
                    result.status = Status::LimitReached;
                    result.error = tracker.ErrorMessage();
                    return result;
                }
            }
            entries.push_back(std::move(entry));
            wanted.push_back(true);
            ++items;
        }
        if (!test_only) {
            if (!plan::CheckTargets(entries, [&](const Entry& entry, size_t i) {
                    return wanted[i] ? &entry : nullptr;
                }, cancelled, result, Narrow)) return result;
            std::error_code ec;
            if (!fs::is_directory(destination, ec) || !fs::is_empty(destination, ec)) {
                result.status = Status::InvalidInput;
                result.error = "Destination must be an existing empty folder";
                return result;
            }
            if (!tracker.CheckDisk(destination, total, true)) {
                result.status = Status::LimitReached;
                result.error = tracker.ErrorMessage();
                return result;
            }
        }
        std::vector<UInt32> indices;
        indices.reserve(static_cast<size_t>(items));
        for (UInt32 i = 0; i < count; ++i) if (wanted[i]) indices.push_back(i);
        const uint64_t outer_written = tracker.TotalWritten();
        std::unique_ptr<Extraction, ComRelease<Extraction>> callback(
            new Extraction(destination, entries, wanted, test_only, cancelled, report, password, tracker, outer_written, total, items));
        const HRESULT extracted = indices.empty() ? S_OK
            : opened.archive->Extract(indices.data(), static_cast<UInt32>(indices.size()), test_only ? 1 : 0, callback.get());
        callback->CleanupIncomplete();
        callback->FinishWrites(IsCancelled(cancelled) || password.refused || tracker.Exceeded() || extracted == E_ABORT);
        if (password.refused) {
            callback.reset();
            if (!test_only) ClearDirectoryContents(destination);
            result.status = Status::NeedPassword;
            result.error = StatusText(result.status);
            return result;
        }
        if (IsCancelled(cancelled)) {
            callback.reset();
            if (!test_only) ClearDirectoryContents(destination);
            result.status = Status::Cancelled;
            result.error = "Cancelled";
            return result;
        }
        if (tracker.Exceeded()) {
            callback.reset();
            if (!test_only) ClearDirectoryContents(destination);
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }
        if (extracted == E_ABORT) {
            callback.reset();
            if (!test_only) ClearDirectoryContents(destination);
            result.status = Status::Cancelled;
            result.error = "Cancelled";
            return result;
        }
        callback->FinishDirs();
        result.files = callback->files;
        result.bytes = test_only ? total : callback->Written();
        if (callback->wrong_password) {
            // A selection may have written public files before an encrypted one
            // failed. VFS retries must start with the original empty staging dir.
            callback.reset();
            if (selection && !test_only) ClearDirectoryContents(destination);
            result.status = Status::WrongPassword;
            result.error = StatusText(result.status);
            return result;
        }
        if (extracted != S_OK || callback->failed || callback->worst != kOpOk) {
            result.status = Status::InvalidArchive;
            result.error = callback->worst == kOpUnsupportedMethod ? "The archive uses a compression method 7-Zip does not support"
                : callback->worst == kOpUnexpectedEnd ? "The archive ends unexpectedly (incomplete download or missing volume)"
                : callback->failed ? "A file could not be written" : "The archive is damaged (CRC or data error)";
            return result;
        }
        result.status = Status::Ok;
    } catch (const std::exception& error) { result.status = Status::IoError; result.error = error.what(); }
    return result;
}

} // namespace

ExtractResult Extract(const std::wstring& path, const std::wstring& destination, bool test_only,
                      const Cancelled& cancelled, const Report& report, const AskPassword& ask,
                      const Budget& budget) {
    return ExtractFiltered(path, destination, test_only, nullptr, cancelled, report, ask, budget);
}

ExtractResult ExtractSelected(const std::wstring& archive_path, const std::vector<std::wstring>& entries,
                              const std::wstring& base, const std::wstring& destination,
                              const Cancelled& cancelled, const Report& report, const AskPassword& ask,
                              const Budget& budget) {
    Selection selection;
    selection.base = SelectionKey(base);
    for (const auto& entry : entries) {
        auto key = SelectionKey(entry);
        // Every pick lies inside the base folder; an empty pick would mean "everything".
        if (key.empty() || !SafeRelativePath(key) || !UnderOrSame(key, selection.base) ||
            (!selection.base.empty() && key.size() <= selection.base.size())) {
            ExtractResult result;
            result.status = Status::InvalidInput;
            result.error = "A selected item is not inside the archive folder: " + Narrow(entry);
            return result;
        }
        selection.entries.push_back(std::move(key));
    }
    if (selection.entries.empty() || (!selection.base.empty() && !SafeRelativePath(selection.base))) {
        ExtractResult result;
        result.status = Status::InvalidInput;
        result.error = "Nothing selected";
        return result;
    }
    return ExtractFiltered(archive_path, destination, false, &selection, cancelled, report, ask, budget);
}

namespace {
std::wstring NormalizeEntryKey(std::wstring_view raw) {
    std::wstring out(raw);
    std::replace(out.begin(), out.end(), L'/', L'\\');
    while (out.size() >= 2 && out[0] == L'.' && out[1] == L'\\') out.erase(0, 2);
    while (!out.empty() && out.front() == L'\\') out.erase(out.begin());
    while (!out.empty() && out.back() == L'\\') out.pop_back();
    return out;
}

bool SameEntryKey(const std::wstring& a, const std::wstring& b) noexcept {
    return a.size() == b.size() &&
           CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()),
                                b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

class SingleEntryExtraction final : public IArchiveExtractCallback, public ICryptoGetTextPassword, public RefCounted<SingleEntryExtraction> {
    UInt32 target_index_;
    fs::path dest_;
    std::wstring volume_dir_;
    const Entry& entry_;
    const Cancelled& cancelled_;
    const Report& report_;
    PasswordState& password_;
    BudgetTracker& tracker_;
    std::unique_ptr<ItemOut, ComRelease<ItemOut>> out_;
    Progress progress_{};
public:
    uint64_t written = 0;
    bool failed = false;
    bool wrong_password = false;
    bool opened_stream = false;
    Int32 worst = kOpOk;

    SingleEntryExtraction(UInt32 target_index, fs::path dest, std::wstring volume_dir, const Entry& entry,
                          const Cancelled& cancelled, const Report& report, PasswordState& password, BudgetTracker& tracker)
        : target_index_(target_index), dest_(std::move(dest)), volume_dir_(std::move(volume_dir)), entry_(entry),
          cancelled_(cancelled), report_(report), password_(password), tracker_(tracker) {
        progress_.current = dest_.filename().wstring();
        progress_.total_items = 1;
        progress_.total_bytes = entry.size;
    }

    void CleanupIncomplete() noexcept {
        if (out_) {
            out_->Close();
            out_.reset();
            DeleteFileW(LongPath(dest_.wstring()).c_str());
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == IID_IUnknown || id == kIID_ExtractCallback || id == kIID_Progress) *out = static_cast<IArchiveExtractCallback*>(this);
        else if (id == kIID_GetTextPassword) *out = static_cast<ICryptoGetTextPassword*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }

    HRESULT STDMETHODCALLTYPE SetTotal(UInt64 total) noexcept override {
        if (total > entry_.size) progress_.total_bytes = total;
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCompleted(const UInt64*) noexcept override {
        if (IsCancelled(cancelled_) || !tracker_.CheckTime()) return E_ABORT;
        if (report_) {
            progress_.completed_bytes = written;
            try { report_(progress_); } catch (...) { return E_ABORT; }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStream(UInt32 index, ISequentialOutStream** out, Int32 mode) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (IsCancelled(cancelled_) || !tracker_.CheckTime()) return E_ABORT;
        if (index != target_index_ || mode != kAskExtract) return S_OK;
        try {
            if (!tracker_.CheckDisk(volume_dir_, 0, true)) return E_ABORT;
            HANDLE file = CreateFileW(LongPath(dest_.wstring()).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (file == INVALID_HANDLE_VALUE) { failed = true; return HRESULT_FROM_WIN32(GetLastError()); }
            out_.reset(new ItemOut(file, cancelled_, tracker_, volume_dir_, written));
            out_->AddRef();
            *out = out_.get();
            opened_stream = true;
            return S_OK;
        } catch (...) {
            failed = true;
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE PrepareOperation(Int32) noexcept override {
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOperationResult(Int32 result) noexcept override {
        if (result == kOpWrongPassword || (entry_.encrypted && (result == kOpDataError || result == kOpCrcError)))
            wrong_password = true;
        if (result != kOpOk && worst == kOpOk) worst = result;
        if (out_) {
            const bool ok = result == kOpOk && !tracker_.Exceeded() && !IsCancelled(cancelled_);
            if (ok && entry_.modified && out_->Handle() != INVALID_HANDLE_VALUE) {
                FILETIME time{static_cast<DWORD>(entry_.modified), static_cast<DWORD>(entry_.modified >> 32)};
                SetFileTime(out_->Handle(), nullptr, nullptr, &time);
            }
            out_->Close();
            out_.reset();
            if (!ok) {
                DeleteFileW(LongPath(dest_.wstring()).c_str());
            } else {
                const DWORD keep = entry_.attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE);
                if (keep) SetFileAttributesW(LongPath(dest_.wstring()).c_str(), keep);
            }
        }
        if (result == kOpOk) progress_.completed_items = 1;
        if (report_) {
            progress_.completed_bytes = written;
            try { report_(progress_); } catch (...) { return E_ABORT; }
        }
        return IsCancelled(cancelled_) || !tracker_.CheckTime() ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE CryptoGetTextPassword(BSTR* out) noexcept override {
        try { return password_.Get(out); } catch (...) { return E_FAIL; }
    }
};
} // namespace

ExtractResult ExtractEntry(const std::wstring& archive_path, const std::wstring& entry_path,
                           const std::wstring& destination_file, const Cancelled& cancelled,
                           const Report& report, const AskPassword& ask, const Budget& budget) {
    ExtractResult result;
    if (!dyn::IsLoaded()) {
        result.status = Status::IoError;
        result.error = LoadErrorMessage();
        return result;
    }
    if (IsCancelled(cancelled)) {
        result.status = Status::Cancelled;
        result.error = StatusText(result.status);
        return result;
    }
    const std::wstring target_key = NormalizeEntryKey(entry_path);
    if (target_key.empty() || !SafeRelativePath(target_key) || destination_file.empty()) {
        result.status = Status::InvalidInput;
        result.error = "Invalid archive entry or destination path";
        return result;
    }
    try {
        std::error_code ec;
        if (fs::exists(destination_file, ec)) {
            result.status = Status::InvalidInput;
            result.error = "Destination file already exists";
            return result;
        }
        const fs::path dest_path(destination_file);
        const fs::path parent_dir = archive_paths::Parent(dest_path);
        if (!parent_dir.empty()) {
            std::error_code dir_ec;
            fs::create_directories(LongPath(parent_dir.wstring()), dir_ec);
            if (dir_ec && !fs::is_directory(LongPath(parent_dir.wstring()), dir_ec)) {
                result.status = Status::IoError;
                result.error = "Cannot create destination directory";
                return result;
            }
        }
        const std::wstring volume_dir = parent_dir.empty() ? fs::current_path(ec).wstring() : parent_dir.wstring();

        BudgetTracker tracker(budget);
        if (!tracker.CheckTime()) {
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }
        PasswordState password;
        password.ask = &ask;
        Opened opened;
        const auto status = OpenFile(archive_path, cancelled, password, tracker, opened, 0);
        if (status != Status::Ok) {
            result.status = status;
            result.error = status == Status::LimitReached ? tracker.ErrorMessage() : StatusText(status);
            return result;
        }

        UInt32 count = 0;
        opened.archive->GetNumberOfItems(&count);
        if (count > budget.max_entries) {
            tracker.Trip(LimitReason::Entries);
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }

        bool found = false;
        UInt32 target_index = 0;
        Entry matched;
        uint64_t path_bytes = 0;
        for (UInt32 i = 0; i < count; ++i) {
            if (IsCancelled(cancelled)) {
                result.status = Status::Cancelled;
                result.error = StatusText(result.status);
                return result;
            }
            if (!tracker.CheckTime()) {
                result.status = Status::LimitReached;
                result.error = tracker.ErrorMessage();
                return result;
            }
            Entry entry;
            if (!ReadEntry(opened.archive.get(), i, entry)) continue;
            path_bytes = SaturatingAdd(path_bytes, static_cast<uint64_t>(entry.path.size()) * sizeof(wchar_t));
            if (path_bytes > budget.max_path_bytes) {
                tracker.Trip(LimitReason::Paths);
                result.status = Status::LimitReached;
                result.error = tracker.ErrorMessage();
                return result;
            }
            const std::wstring key = NormalizeEntryKey(entry.path);
            if (!SameEntryKey(key, target_key)) continue;
            if (entry.link) {
                result.skipped_links = 1;
                result.status = Status::InvalidInput;
                result.error = "Archive entry is a link and was skipped for safety";
                return result;
            }
            if (entry.dir) {
                result.status = Status::InvalidInput;
                result.error = "Archive entry is a directory";
                return result;
            }
            if (!SafeRelativePath(entry.path)) {
                result.status = Status::InvalidArchive;
                result.error = "The archive contains an unsafe path: " + Narrow(entry.path);
                return result;
            }
            target_index = i;
            matched = std::move(entry);
            found = true;
            break;
        }
        if (!found) {
            result.status = Status::InvalidInput;
            result.error = "Archive entry not found";
            return result;
        }
        if (matched.size > budget.max_single_bytes || matched.size > budget.max_total_bytes) {
            tracker.Trip(LimitReason::Size);
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }
        if (!tracker.CheckDisk(volume_dir, 0, true)) {
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }

        std::unique_ptr<SingleEntryExtraction, ComRelease<SingleEntryExtraction>> callback(
            new SingleEntryExtraction(target_index, dest_path, volume_dir, matched, cancelled, report, password, tracker));
        const HRESULT extracted = opened.archive->Extract(&target_index, 1, 0, callback.get());
        callback->CleanupIncomplete();
        auto cleanup_partial = [&]() noexcept {
            DeleteFileW(LongPath(destination_file).c_str());
        };
        if (password.refused) {
            cleanup_partial();
            result.status = Status::NeedPassword;
            result.error = StatusText(result.status);
            return result;
        }
        if (IsCancelled(cancelled)) {
            cleanup_partial();
            result.status = Status::Cancelled;
            result.error = "Cancelled";
            return result;
        }
        if (tracker.Exceeded()) {
            cleanup_partial();
            result.status = Status::LimitReached;
            result.error = tracker.ErrorMessage();
            return result;
        }
        if (extracted == E_ABORT) {
            cleanup_partial();
            result.status = Status::Cancelled;
            result.error = "Cancelled";
            return result;
        }
        if (callback->wrong_password) {
            cleanup_partial();
            result.status = Status::WrongPassword;
            result.error = StatusText(result.status);
            return result;
        }
        if (extracted != S_OK || callback->failed || callback->worst != kOpOk || !callback->opened_stream) {
            cleanup_partial();
            result.status = Status::InvalidArchive;
            result.error = callback->worst == kOpUnsupportedMethod ? "The archive uses a compression method 7-Zip does not support"
                : callback->worst == kOpUnexpectedEnd ? "The archive ends unexpectedly (incomplete download or missing volume)"
                : callback->failed ? "The file could not be written" : "The archive is damaged (CRC or data error)";
            return result;
        }
        result.files = 1;
        result.bytes = callback->written;
        result.status = Status::Ok;
    } catch (const std::exception& error) {
        DeleteFileW(LongPath(destination_file).c_str());
        result.status = Status::IoError;
        result.error = error.what();
    }
    return result;
}

#if PULSE_HAS_RUST_ARCHIVE
namespace {
// ---- ZIP writing through native/pulse_archive -----------------------------
// A ZIP without password or volumes at level 1-9 is written by the Rust
// engine: files cut into 1 MiB pieces deflated on every core (7-Zip's zip
// writer deflates one file per thread). At maximum and ultra 7-Zip's
// multi-pass deflate makes files about 3 % smaller, at 13-27x the time;
// speed wins. Entries that are read-only, hidden or system carry their
// Windows attributes MS-DOS host style, as 7-Zip writes them; the rest a
// Unix mode. Store (level 0), passwords and volumes stay with 7-Zip.
static_assert(sizeof(PulseZipEntry) == 40 && sizeof(PulseZipOutcome) == 32, "shared with native/pulse_archive");

// 7-Zip's levels on zlib's 1-9. 7-Zip's zip writer makes the same file at
// fastest and fast; zlib's 3 comes within 2 % of it (zlib's 1 is 30 % larger
// on source code for 20 % less time). Normal is zlib's default 6, maximum
// and ultra its best.
uint32_t RustZipLevel(unsigned level) {
    return level <= 3 ? 3u : level <= 5 ? 6u : 9u;
}

// ZIP's MS-DOS stamp: local time of that date, 1980-01-01 at the earliest.
uint32_t DosDateTime(const FILETIME& utc) {
    SYSTEMTIME u{}, t{};
    if (!FileTimeToSystemTime(&utc, &u) || !SystemTimeToTzSpecificLocalTime(nullptr, &u, &t) || t.wYear < 1980)
        return (0u << 9 | 1u << 5 | 1u) << 16;
    if (t.wYear > 2107) return (127u << 9 | 12u << 5 | 31u) << 16 | (23u << 11 | 59u << 5 | 29u);
    const uint32_t date = static_cast<uint32_t>((t.wYear - 1980) << 9 | t.wMonth << 5 | t.wDay);
    const uint32_t time = static_cast<uint32_t>(t.wHour << 11 | t.wMinute << 5 | t.wSecond / 2);
    return date << 16 | time;
}

int64_t UnixSeconds(const FILETIME& utc) {
    const uint64_t t = (static_cast<uint64_t>(utc.dwHighDateTime) << 32) | utc.dwLowDateTime;
    if (t <= 116444736000000000ull) return -1;
    return static_cast<int64_t>((t - 116444736000000000ull) / 10000000ull);
}

// One read at a time when a source is on a spinning, removable or network
// disk, or one that does not say (parallel reads there only seek); the
// deflating stays parallel.
bool SerialReads(const std::vector<Item>& items) {
    std::set<wchar_t> seen;
    for (const Item& item : items) {
        const std::wstring& p = item.path;
        if (p.size() < 3 || p[1] != L':' || !iswalpha(p[0])) return true;  // UNC and the like
        const wchar_t letter = static_cast<wchar_t>(towupper(p[0]));
        if (!seen.insert(letter).second) continue;
        const wchar_t root[] = {letter, L':', L'\\', 0};
        if (GetDriveTypeW(root) != DRIVE_FIXED) return true;
        const wchar_t device[] = {L'\\', L'\\', L'.', L'\\', letter, L':', 0};
        HANDLE volume = CreateFileW(device, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (volume == INVALID_HANDLE_VALUE) return true;
        STORAGE_PROPERTY_QUERY query{};
        query.PropertyId = StorageDeviceSeekPenaltyProperty;
        query.QueryType = PropertyStandardQuery;
        DEVICE_SEEK_PENALTY_DESCRIPTOR penalty{};
        DWORD got = 0;
        const BOOL ok = DeviceIoControl(volume, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &penalty, sizeof(penalty), &got, nullptr);
        CloseHandle(volume);
        if (!ok || got < sizeof(penalty) || penalty.IncursSeekPenalty) return true;
    }
    return false;
}

// A reader can briefly hold the completed temp file without FILE_SHARE_DELETE.
// Retry only the rename, never the encoder or an existing destination.
DWORD PublishArchive(const std::wstring& temp, const std::wstring& target, const Cancelled& cancelled) {
    const auto from = LongPath(temp);
    const auto to = LongPath(target);
    DWORD failure = ERROR_SUCCESS;
    for (DWORD delay : {0u, 16u, 32u, 64u, 128u, 256u}) {
        while (delay) {
            if (IsCancelled(cancelled)) return ERROR_CANCELLED;
            const DWORD slice = std::min<DWORD>(delay, 16);
            Sleep(slice);
            delay -= slice;
        }
        if (IsCancelled(cancelled)) return ERROR_CANCELLED;
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) return ERROR_SUCCESS;
        failure = GetLastError();
        if (failure != ERROR_SHARING_VIOLATION && failure != ERROR_LOCK_VIOLATION) break;
    }
    return failure;
}

// Writes `items` to `target` (which must not exist, as 7-Zip's CREATE_NEW
// requires): the Rust engine writes to a short name in a private, same-volume
// temporary directory, then takes the destination name without replacing it. `tar`: a .tar (level 0) or a
// .tar.gz instead of a ZIP. The tar is GNU style as 7-Zip writes it (UTF-8
// names, long-name records); the gzip is one member deflated in pieces on
// every core (pigz's way) where 7-Zip writes a temporary .tar first and then
// deflates it on one core.
Status WriteZipRust(const std::vector<Item>& items, uint64_t total, unsigned level, const std::wstring& target,
                    std::vector<std::wstring>& outputs, std::string& error, const Cancelled& cancelled, const Report& report,
                    bool tar = false) {
    if (GetFileAttributesW(LongPath(target).c_str()) != INVALID_FILE_ATTRIBUTES) {
        error = ArchiveIoError("archive already exists", ERROR_FILE_EXISTS);
        return Status::IoError;
    }
    // Appending a suffix to the target can exceed the filesystem's component limit.
    TempFolder staging;
    const std::wstring temp = (staging.Create(fs::path(target).parent_path()) / L"archive.tmp").wstring();
    std::vector<std::wstring> paths(items.size()), names(items.size());
    std::vector<PulseZipEntry> entries(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const Item& item = items[i];
        if (!item.dir) paths[i] = LongPath(item.path);
        names[i] = item.name;
        std::replace(names[i].begin(), names[i].end(), L'\\', L'/');
        PulseZipEntry& e = entries[i];
        e.path = item.dir ? nullptr : paths[i].c_str();
        e.name = names[i].c_str();
        e.size = item.size;
        e.unix_mtime = UnixSeconds(item.modified);
        e.dos_datetime = DosDateTime(item.modified);
        e.flags = item.dir ? PULSE_ZIP_DIR : 0u;
        constexpr DWORD kKept = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
        if (item.attributes & kKept) e.flags |= PULSE_ZIP_DOS_ATTRS | ((item.attributes & 0xFFFFu) << 16);
    }
    PulseZipOptions options{};
    const unsigned cores = std::thread::hardware_concurrency();
    options.threads = std::clamp(cores ? cores : 4u, 1u, 32u);
    options.level = RustZipLevel(level);
    options.serial_reads = SerialReads(items) ? 1u : 0u;
    // Progress comes back on this thread after every piece written; it also
    // passes cancellation on.
    struct Context {
        const Cancelled& cancelled;
        const Report& report;
        std::atomic<bool> stop{false};
        Progress progress;
        ULONGLONG last = 0;
    } context{cancelled, report};
    context.progress.total_bytes = total;
    context.progress.total_items = items.size();
    const auto on_progress = [](void* raw, uint64_t done, uint64_t) {
        auto& c = *static_cast<Context*>(raw);
        if (IsCancelled(c.cancelled)) c.stop.store(true);
        const ULONGLONG now = GetTickCount64();
        if (now - c.last < 50 && done < c.progress.total_bytes) return;
        c.last = now;
        c.progress.completed_bytes = std::min(done, c.progress.total_bytes);
        try { if (c.report) c.report(c.progress); } catch (...) {}
    };
    PulseZipOutcome outcome{};
    if (tar) {
        PulseTarOptions tar_options{};
        tar_options.threads = options.threads;
        tar_options.level = level ? options.level : 0;
        tar_options.serial_reads = options.serial_reads;
        pulse_tar_create(LongPath(temp).c_str(), entries.data(), entries.size(), &tar_options, &context.stop, on_progress, &context, &outcome);
    } else {
        pulse_zip_create(LongPath(temp).c_str(), entries.data(), entries.size(), &options, &context.stop, on_progress, &context, &outcome);
    }
    if (outcome.status != 0 || IsCancelled(cancelled)) {
        SetFileAttributesW(LongPath(temp).c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(LongPath(temp).c_str());
        if (outcome.status == ERROR_CANCELLED || IsCancelled(cancelled)) return Status::Cancelled;
        error = ArchiveIoError(tar ? "pulse_tar_create" : "pulse_zip_create", outcome.status);
        if (outcome.failed_entry < items.size()) error += " cannot read " + Narrow(items[outcome.failed_entry].path);
        return Status::IoError;
    }
    SetFileAttributesW(LongPath(temp).c_str(), FILE_ATTRIBUTE_NORMAL);
    if (const DWORD failure = PublishArchive(temp, target, cancelled); failure != ERROR_SUCCESS) {
        DeleteFileW(LongPath(temp).c_str());
        if (failure == ERROR_CANCELLED) return Status::Cancelled;
        error = ArchiveIoError("MoveFileExW(publish archive)", failure);
        return Status::IoError;
    }
    outputs.push_back(target);
    context.progress.completed_bytes = total;
    context.progress.completed_items = items.size();
    try { if (report) report(context.progress); } catch (...) {}
    return Status::Ok;
}
} // namespace
#endif

std::wstring FormatExtension(Format format) {
    switch (format) {
    case Format::Zip: return L".zip";
    case Format::Tar: return L".tar";
    case Format::TarGz: return L".tar.gz";
    case Format::TarXz: return L".tar.xz";
    case Format::TarBz2: return L".tar.bz2";
    default: return L".7z";
    }
}

CreateResult Create(const std::vector<std::wstring>& sources, const std::wstring& destination, const std::wstring& name,
                    const CreateOptions& options, const Cancelled& cancelled, const Report& report) {
    CreateResult result;
    if (sources.empty() || name.empty() || name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos || !SafeRelativePath(name) ||
        options.level > 9) {
        result.status = Status::InvalidInput;
        result.error = "Invalid archive name or options";
        return result;
    }
    try {
        std::vector<Item> items;
        std::set<std::wstring> names;
        uint64_t total = 0;
        for (const auto& source : sources) {
            const fs::path path(source);
            if (!path.is_absolute()) { result.status = Status::InvalidInput; result.error = "Sources must be absolute paths"; return result; }
            Collect(source, path.filename().wstring(), 0, items, names, total, result.skipped, cancelled);
        }
        if (items.empty()) { result.status = Status::InvalidInput; result.error = "Nothing to compress"; return result; }
        const fs::path target = fs::path(destination) / name;
        const bool tarred = options.format == Format::TarGz || options.format == Format::TarXz || options.format == Format::TarBz2;
        std::vector<Prop> props;
        std::wstring password;
        struct WipePassword {
            std::wstring& ref;
            ~WipePassword() { if (!ref.empty()) SecureZeroMemory(ref.data(), ref.size() * sizeof(wchar_t)); }
        } wipe_password{password};
        switch (options.format) {
        case Format::SevenZip: {
            props.push_back(Uint(L"x", options.level));
            props.push_back(Flag(L"s", options.solid && options.level > 0));
            const auto plan = create_budget::Plan(options.level, std::thread::hardware_concurrency(), total, EncoderBudget());
            props.push_back(Uint(L"mt", plan.threads));
            if (plan.limit_dictionary) props.push_back(Text(L"0d", L"128m"));
            if (!options.password.empty()) {
                password = options.password;
                props.push_back(Flag(L"he", options.encrypt_names));
            }
            break;
        }
        case Format::Zip:
            props.push_back(Uint(L"x", options.level));
            props.push_back(Flag(L"mt", true));
            props.push_back(Flag(L"cu", true));  // UTF-8 names
            if (!options.password.empty()) {
                password = options.password;
                props.push_back(Text(L"em", options.zip_aes ? L"AES256" : L"ZipCrypto"));
            }
            break;
        default:
            break;
        }
        Status status;
#if PULSE_HAS_RUST_ARCHIVE
        const bool rust_zip = options.format == Format::Zip && options.password.empty() && options.volume_size == 0 &&
                              options.level > 0 && pulse_archive_abi_version() >= 5;
        // .tar and .tar.gz (no volumes) the same way; level 0 of a .tar.gz is
        // 7-Zip's fastest gzip, as below.
        const bool rust_tar = (options.format == Format::Tar || options.format == Format::TarGz) && options.password.empty() &&
                              options.volume_size == 0 && pulse_archive_abi_version() >= 6;
#else
        const bool rust_zip = false, rust_tar = false;
#endif
        if (rust_zip) {
#if PULSE_HAS_RUST_ARCHIVE
            status = WriteZipRust(items, total, options.level, target.wstring(), result.outputs, result.error, cancelled, report);
#endif
        } else if (rust_tar) {
#if PULSE_HAS_RUST_ARCHIVE
            const unsigned tar_level = options.format == Format::Tar ? 0u : options.level ? options.level : 1u;
            status = WriteZipRust(items, total, tar_level, target.wstring(), result.outputs, result.error, cancelled, report, true);
#endif
        } else if (!tarred) {
            status = Write(options.format == Format::Zip ? L"zip" : options.format == Format::Tar ? L"tar" : L"7z", items, total,
                           std::move(props), password, target.wstring(), options.volume_size, result.outputs, result.error, cancelled, report);
        } else {
            // Two passes, like tar + gzip: the tar goes to a temporary file first.
            TempFolder temp;
            std::wstring tar_name = name;
            const auto dot = tar_name.find_last_of(L'.');
            tar_name = dot == std::wstring::npos ? tar_name + L".tar" : tar_name.substr(0, dot);
            if (Lower(fs::path(tar_name).extension().wstring()) != L".tar") tar_name += L".tar";
            const auto tar_path = (temp.Create(destination) / tar_name).wstring();
            SetFileAttributesW(LongPath(tar_path).c_str(), FILE_ATTRIBUTE_HIDDEN);
            std::vector<std::wstring> ignored;
            status = Write(L"tar", items, total, {}, {}, tar_path, 0, ignored, result.error, cancelled,
                           [&](const Progress& value) { Progress half = value; half.completed_bytes /= 2; if (report) report(half); });
            if (status == Status::Ok) {
                WIN32_FILE_ATTRIBUTE_DATA data{};
                GetFileAttributesExW(LongPath(tar_path).c_str(), GetFileExInfoStandard, &data);
                Item tar{tar_path, tar_name, false, (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow, data.ftLastWriteTime, FILE_ATTRIBUTE_NORMAL};
                std::vector<Item> single{tar};
                std::vector<Prop> level;
                level.push_back(Uint(L"x", options.level ? options.level : 1));
                if (options.format != Format::TarBz2) level.push_back(Flag(L"mt", true));
                const wchar_t* handler = options.format == Format::TarGz ? L"gzip" : options.format == Format::TarXz ? L"xz" : L"bzip2";
                status = Write(handler, single, tar.size, std::move(level), {}, target.wstring(), options.volume_size, result.outputs,
                               result.error, cancelled, [&](const Progress& value) {
                                   Progress second = value;
                                   second.total_bytes = tar.size;
                                   second.completed_bytes = tar.size / 2 + value.completed_bytes / 2;
                                   if (report) report(second);
                               });
            }
        }
        result.status = status;
        if (status != Status::Ok) {
            for (const auto& output : result.outputs) DeleteFileW(LongPath(output).c_str());
            result.outputs.clear();
            if (result.error.empty()) result.error = StatusText(status);
            return result;
        }
        for (const auto& item : items) if (!item.dir) ++result.files;
        result.bytes = total;
    } catch (const std::length_error& error) { result.status = Status::LimitReached; result.error = error.what(); }
    catch (const std::exception& error) {
        result.status = IsCancelled(cancelled) ? Status::Cancelled : Status::IoError;
        result.error = error.what();
    }
    return result;
}

#if PULSE_HAS_RUST_ARCHIVE
namespace {
// ---- checksums through native/pulse_archive -------------------------------
// CRC32 (PCLMULQDQ), SHA-1 and SHA-256 by the Rust engine: the three digests
// of a big file on three threads, several files at once on SSDs. Same values,
// same per-file messages as the loop below, which an older engine keeps.
static_assert(sizeof(PulseChecksumItem) == 80, "shared with native/pulse_archive");

std::vector<HashResult> HashRust(const std::vector<std::wstring>& files, std::vector<char> folder, uint64_t total,
                                 const Cancelled& cancelled, const Report& report) {
    std::vector<std::wstring> paths(files.size());
    std::vector<PulseChecksumItem> items;
    std::vector<size_t> slot(files.size(), SIZE_MAX);
    std::vector<Item> sources;
    for (size_t i = 0; i < files.size(); ++i) {
        if (folder[i]) continue;  // CreateFileW refuses a folder: "cannot open", as below
        paths[i] = LongPath(files[i]);
        slot[i] = items.size();
        PulseChecksumItem item{};
        item.path = paths[i].c_str();
        items.push_back(item);
        Item source;
        source.path = files[i];
        sources.push_back(std::move(source));
    }
    const unsigned cores = std::thread::hardware_concurrency();
    const uint32_t threads = SerialReads(sources) ? 1u : std::clamp(cores ? cores : 4u, 1u, 8u);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> done{0};
    std::mutex lock;
    std::condition_variable finished_cv;
    bool finished = false;
    {
        struct Joiner {
            std::thread t;
            std::atomic<bool>& stop;
            ~Joiner() { if (t.joinable()) { stop.store(true); t.join(); } }
        } runner{{}, stop};
        runner.t = std::thread([&] {
            pulse_checksum_files(items.data(), items.size(), threads, &stop, &done);
            std::lock_guard guard(lock);
            finished = true;
            finished_cv.notify_all();
        });
        Progress progress;
        progress.total_items = files.size();
        progress.total_bytes = total;
        for (unsigned tick = 0;; ++tick) {
            if (tick % 4 == 0 && report) {
                progress.completed_bytes = std::min(done.load(std::memory_order_relaxed), total);
                try { report(progress); } catch (...) {}
            }
            if (IsCancelled(cancelled)) stop.store(true);
            std::unique_lock guard(lock);
            if (finished_cv.wait_for(guard, std::chrono::milliseconds(25), [&] { return finished; })) break;
        }
        runner.t.join();
    }
    std::vector<HashResult> results;
    results.reserve(files.size());
    for (size_t i = 0; i < files.size(); ++i) {
        HashResult result;
        result.path = files[i];
        if (slot[i] == SIZE_MAX) {
            result.error = "cannot open";
        } else {
            const PulseChecksumItem& item = items[slot[i]];
            if (item.status == PULSE_CHECKSUM_CANCELLED) return results;  // as below: the finished ones
            result.size = item.size;
            if (item.status == PULSE_CHECKSUM_OPEN) result.error = "cannot open";
            else if (item.status != PULSE_CHECKSUM_OK) result.error = "read failed";
            else {
                char text[9];
                sprintf_s(text, "%08x", item.crc32);
                result.crc32 = text;
                result.sha1 = Hex(item.sha1, sizeof(item.sha1));
                result.sha256 = Hex(item.sha256, sizeof(item.sha256));
            }
        }
        results.push_back(std::move(result));
    }
    Progress progress;
    progress.total_items = progress.completed_items = files.size();
    progress.total_bytes = progress.completed_bytes = total;
    try { if (report) report(progress); } catch (...) {}
    return results;
}
} // namespace
#endif

std::vector<HashResult> Hash(const std::vector<std::wstring>& files, const Cancelled& cancelled, const Report& report) {
    std::vector<HashResult> results;
    Progress progress;
    progress.total_items = files.size();
    std::vector<char> folder(files.size(), 0);
    for (size_t i = 0; i < files.size(); ++i) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(LongPath(files[i]).c_str(), GetFileExInfoStandard, &data)) continue;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) folder[i] = 1;
        else progress.total_bytes += (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    }
#if PULSE_HAS_RUST_ARCHIVE
    if (pulse_archive_abi_version() >= 6) {
        return HashRust(files, std::move(folder), progress.total_bytes, cancelled, report);
    }
#endif
    std::vector<uint8_t> buffer(1u << 20);
    for (const auto& file : files) {
        HashResult item;
        item.path = file;
        progress.current = fs::path(file).filename().wstring();
        HANDLE handle = CreateFileW(LongPath(file).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (handle == INVALID_HANDLE_VALUE) { item.error = "cannot open"; results.push_back(std::move(item)); continue; }
        Hasher sha1(BCRYPT_SHA1_ALGORITHM), sha256(BCRYPT_SHA256_ALGORITHM);
        uint32_t crc = 0;
        for (;;) {
            if (IsCancelled(cancelled)) { CloseHandle(handle); return results; }
            DWORD read = 0;
            if (!ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) { item.error = "read failed"; break; }
            if (!read) break;
            crc = Crc32(crc, buffer.data(), read);
            sha1.Add(buffer.data(), read);
            sha256.Add(buffer.data(), read);
            item.size += read;
            progress.completed_bytes += read;
            if (report) report(progress);
        }
        CloseHandle(handle);
        if (item.error.empty()) {
            char text[9];
            sprintf_s(text, "%08x", crc);
            item.crc32 = text;
            item.sha1 = sha1.Finish();
            item.sha256 = sha256.Finish();
        }
        ++progress.completed_items;
        results.push_back(std::move(item));
    }
    return results;
}

// ---- modification -----------------------------------------------------------
namespace {
// One item of the rewritten archive: an existing one (copied, or renamed) or a new one from disk.
struct Slot {
    UInt32 archive_index = UINT32_MAX;
    int item = -1;          // index into the new items; -1 = existing
    bool renamed = false;
    std::wstring name;      // renamed: the new path
};

class Modification final : public IArchiveUpdateCallback, public ICryptoGetTextPassword2, public ICryptoGetTextPassword,
                           public RefCounted<Modification> {
    IInArchive* in_;
    const std::vector<Slot>& slots_;
    const std::vector<Item>& items_;
    PasswordState& password_;
    const Cancelled& cancelled_;
    const Report& report_;
    Progress progress_;
public:
    bool failed = false;
    Modification(IInArchive* in, const std::vector<Slot>& slots, const std::vector<Item>& items, PasswordState& password,
                 uint64_t total, const Cancelled& cancelled, const Report& report)
        : in_(in), slots_(slots), items_(items), password_(password), cancelled_(cancelled), report_(report) {
        progress_.total_bytes = total;
        progress_.total_items = items.size();
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == IID_IUnknown || id == kIID_UpdateCallback || id == kIID_Progress) *out = static_cast<IArchiveUpdateCallback*>(this);
        else if (id == kIID_GetTextPassword2) *out = static_cast<ICryptoGetTextPassword2*>(this);
        else if (id == kIID_GetTextPassword) *out = static_cast<ICryptoGetTextPassword*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return DoAddRef(); }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return DoRelease(); }
    HRESULT STDMETHODCALLTYPE SetTotal(UInt64 total) noexcept override {
        if (total) progress_.total_bytes = total;
        return IsCancelled(cancelled_) ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCompleted(const UInt64* value) noexcept override {
        if (value) progress_.completed_bytes = std::min<uint64_t>(*value, progress_.total_bytes ? progress_.total_bytes : *value);
        try { if (report_) report_(progress_); } catch (...) {}
        return IsCancelled(cancelled_) ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetUpdateItemInfo(UInt32 index, Int32* data, Int32* props, UInt32* archive_index) noexcept override {
        if (index >= slots_.size()) return E_INVALIDARG;
        const auto& slot = slots_[index];
        const bool fresh = slot.item >= 0;
        if (data) *data = fresh ? 1 : 0;
        if (props) *props = fresh || slot.renamed ? 1 : 0;
        if (archive_index) *archive_index = fresh ? UINT32_MAX : slot.archive_index;
        return IsCancelled(cancelled_) ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetProperty(UInt32 index, PROPID id, PROPVARIANT* value) noexcept override {
        if (!value || index >= slots_.size()) return E_INVALIDARG;
        PropVariantInit(value);
        const auto& slot = slots_[index];
        if (slot.item < 0) {
            // Renamed: the new path, everything else as the archive has it.
            if (id == kpidPath) {
                value->vt = VT_BSTR;
                value->bstrVal = dyn::AllocBstr(slot.name.c_str());
                return value->bstrVal ? S_OK : E_OUTOFMEMORY;
            }
            return in_->GetProperty(slot.archive_index, id, value);
        }
        const auto& item = items_[static_cast<size_t>(slot.item)];
        switch (id) {
        case kpidPath: value->vt = VT_BSTR; value->bstrVal = dyn::AllocBstr(item.name.c_str()); return value->bstrVal ? S_OK : E_OUTOFMEMORY;
        case kpidIsDir: value->vt = VT_BOOL; value->boolVal = item.dir ? VARIANT_TRUE : VARIANT_FALSE; break;
        case kpidSize: value->vt = VT_UI8; value->uhVal.QuadPart = item.size; break;
        case kpidMTime: value->vt = VT_FILETIME; value->filetime = item.modified; break;
        case kpidAttrib: value->vt = VT_UI4; value->ulVal = item.attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_REPARSE_POINT); break;
        case kpidIsAnti: value->vt = VT_BOOL; value->boolVal = VARIANT_FALSE; break;
        default: break;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStream(UInt32 index, ISequentialInStream** stream) noexcept override {
        if (!stream || index >= slots_.size()) return E_INVALIDARG;
        *stream = nullptr;
        const auto& slot = slots_[index];
        if (slot.item < 0) return S_OK;
        const auto& item = items_[static_cast<size_t>(slot.item)];
        progress_.current = item.name;
        if (item.dir) return S_OK;
        HANDLE file = CreateFileW(LongPath(item.path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE) { failed = true; return HRESULT_FROM_WIN32(GetLastError()); }
        try { *stream = new ItemIn(file, cancelled_); } catch (...) { CloseHandle(file); return E_OUTOFMEMORY; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOperationResult(Int32 result) noexcept override {
        ++progress_.completed_items;
        return result == kOpOk && !IsCancelled(cancelled_) ? S_OK : E_ABORT;
    }
    // New data is encrypted with the archive's own password when it has one (asked while opening).
    HRESULT STDMETHODCALLTYPE CryptoGetTextPassword2(Int32* defined, BSTR* password) noexcept override {
        if (!defined || !password) return E_POINTER;
        *defined = password_.known && !password_.value.empty() ? 1 : 0;
        *password = dyn::AllocBstr(password_.known ? password_.value.c_str() : L"");
        return *password ? S_OK : E_OUTOFMEMORY;
    }
    // Repacking a solid block that holds a changed item decrypts it first.
    HRESULT STDMETHODCALLTYPE CryptoGetTextPassword(BSTR* out) noexcept override {
        try { return password_.Get(out); } catch (...) { return E_FAIL; }
    }
};

std::wstring UniqueTick() {
    return std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
}
} // namespace

ModifyResult Modify(const std::wstring& path, const std::vector<Change>& requested, const std::wstring& backup_dir,
                    const Cancelled& cancelled, const Report& report, const AskPassword& ask) {
    ModifyResult result;
    if (!dyn::IsLoaded()) {
        result.status = Status::IoError;
        result.error = LoadErrorMessage();
        return result;
    }
    fs::path temp_file;
    const auto fail = [&](Status status, std::string error) {
        if (!temp_file.empty()) DeleteFileW(LongPath(temp_file.wstring()).c_str());
        result.status = status;
        result.error = std::move(error);
        return result;
    };
    try {
        if (requested.empty()) return fail(Status::InvalidInput, "Nothing to change");
        std::vector<Change> changes = requested;
        for (auto& change : changes) {
            change.path = SelectionKey(change.path);
            change.target = SelectionKey(change.target);
            if (change.path.empty() || !SafeRelativePath(change.path))
                return fail(Status::InvalidInput, "Invalid path in the archive: " + Narrow(change.path));
            if (change.kind == Change::Kind::Put && change.source.empty())
                return fail(Status::InvalidInput, "Nothing to add");
            if (change.kind == Change::Kind::Rename) {
                if (change.target.empty() || !SafeRelativePath(change.target))
                    return fail(Status::InvalidInput, "Invalid new name: " + Narrow(change.target));
                // Into itself is impossible; only a case change may keep the same key.
                if (UnderOrSame(change.target, change.path) && change.target.size() != change.path.size())
                    return fail(Status::InvalidInput, "A folder cannot be moved into itself");
            }
        }
        Budget budget = Budget::DefaultExtractBudget();
        budget.expand_wrappers = false;  // a .tar.gz is never rewritten through its wrapper
        BudgetTracker tracker(budget);
        PasswordState password;
        password.ask = &ask;
        Opened opened;
        const auto status = OpenFile(path, cancelled, password, tracker, opened, 0);
        if (status != Status::Ok) return fail(status, StatusText(status));
        if (opened.nested || !WritableFormat(opened.format))
            return fail(Status::Unsupported, "This archive format is read-only: " + Narrow(opened.format));
        IOutArchive* writer_raw = nullptr;
        if (opened.archive->QueryInterface(kIID_OutArchive, reinterpret_cast<void**>(&writer_raw)) != S_OK || !writer_raw)
            return fail(Status::Unsupported, "7-Zip cannot update this archive");
        std::unique_ptr<IOutArchive, ComRelease<IOutArchive>> writer(writer_raw);

        UInt32 count = 0;
        opened.archive->GetNumberOfItems(&count);
        std::vector<bool> matched(changes.size(), false);
        std::vector<Slot> slots;
        slots.reserve(count);
        std::set<std::wstring> final_names;
        const auto claim = [&](const std::wstring& name) {
            if (!final_names.insert(Lower(name)).second)
                throw std::invalid_argument("An item named " + Narrow(name) + " already exists in the archive");
        };
        std::vector<std::wstring> kept_names;
        std::vector<Entry> all_entries(count);
        UInt32 probe = UINT32_MAX;  // smallest encrypted file: proves the password before anything is written
        for (UInt32 i = 0; i < count; ++i) {
            if (IsCancelled(cancelled)) return fail(Status::Cancelled, "Cancelled");
            Entry& entry = all_entries[i];
            const bool listed = ReadEntry(opened.archive.get(), i, entry);
            if (listed && entry.encrypted && !entry.dir && (probe == UINT32_MAX || entry.size < all_entries[probe].size)) probe = i;
            Slot slot;
            slot.archive_index = i;
            bool drop = false;
            if (listed && !entry.path.empty()) {
                for (size_t c = 0; c < changes.size(); ++c) {
                    const auto& change = changes[c];
                    if (!UnderOrSame(entry.path, change.path)) continue;
                    matched[c] = true;
                    if (change.kind == Change::Kind::Rename) {
                        slot.renamed = true;
                        slot.name = change.target + entry.path.substr(change.path.size());
                    } else {
                        drop = true;  // deleted, or replaced by what Put brings
                        if (change.kind == Change::Kind::Delete && !entry.dir) ++result.removed;
                    }
                }
            }
            if (drop) continue;
            if (slot.renamed && !entry.dir) ++result.renamed;
            if (listed && !entry.path.empty()) kept_names.push_back(slot.renamed ? slot.name : entry.path);
            slots.push_back(std::move(slot));
        }
        for (size_t c = 0; c < changes.size(); ++c)
            if (changes[c].kind == Change::Kind::Rename && !matched[c])
                return fail(Status::InvalidInput, "Not in the archive: " + Narrow(changes[c].path));
        for (const auto& name : kept_names) claim(name);

        if (probe != UINT32_MAX) {
            std::vector<bool> wanted(count, false);
            wanted[probe] = true;
            const Report silent;
            std::unique_ptr<Extraction, ComRelease<Extraction>> check(new Extraction(
                fs::path(), all_entries, wanted, true, cancelled, silent, password, tracker, 0, all_entries[probe].size, 1));
            const HRESULT tested = opened.archive->Extract(&probe, 1, 1, check.get());
            if (password.refused) return fail(Status::NeedPassword, StatusText(Status::NeedPassword));
            if (IsCancelled(cancelled)) return fail(Status::Cancelled, "Cancelled");
            if (check->wrong_password) return fail(Status::WrongPassword, StatusText(Status::WrongPassword));
            if (tested != S_OK || check->worst != kOpOk) return fail(Status::InvalidArchive, "The archive is damaged (CRC or data error)");
        }
        std::vector<Item> items;
        std::set<std::wstring> new_names;
        uint64_t total = 0, skipped = 0;
        for (const auto& change : changes)
            if (change.kind == Change::Kind::Put)
                Collect(change.source, change.path, 0, items, new_names, total, skipped, cancelled);
        for (size_t i = 0; i < items.size(); ++i) {
            claim(items[i].name);
            Slot slot;
            slot.item = static_cast<int>(i);
            slots.push_back(std::move(slot));
            if (!items[i].dir) ++result.added;
        }

        const fs::path target(path);
        const fs::path folder = archive_paths::Parent(target);
        const std::wstring leaf = target.filename().wstring();
        const std::wstring tick = UniqueTick();
        temp_file = folder / (L"." + leaf + L".pulse-" + tick + L".tmp");
        HANDLE file = CreateFileW(LongPath(temp_file.wstring()).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            temp_file.clear();
            return fail(Status::IoError, "Cannot write beside the archive (Win32 error " + std::to_string(error) + ")");
        }
        std::unique_ptr<FileOut, ComRelease<FileOut>> out(new FileOut(file, cancelled));
        std::unique_ptr<Modification, ComRelease<Modification>> callback(
            new Modification(opened.archive.get(), slots, items, password, total, cancelled, report));
        const HRESULT updated = writer->UpdateItems(out.get(), static_cast<UInt32>(slots.size()), callback.get());
        const bool closed = out->Close();
        const bool source_failed = callback->failed;
        // Let go of the archive before it is replaced.
        callback.reset();
        writer.reset();
        opened.archive.reset();
        opened.outers.clear();
        opened.temps.clear();
        if (password.refused) return fail(Status::NeedPassword, StatusText(Status::NeedPassword));
        if (IsCancelled(cancelled) || updated == E_ABORT) return fail(Status::Cancelled, "Cancelled");
        if (updated != S_OK || !closed)
            return fail(source_failed ? Status::IoError : Status::InvalidArchive,
                        source_failed ? "A file to add could not be read" : "Writing the updated archive failed");

        const fs::path local_backup = folder / (L"." + leaf + L".pulse-bak-" + tick);
        const bool keep = !backup_dir.empty();
        if (!ReplaceFileW(LongPath(path).c_str(), LongPath(temp_file.wstring()).c_str(),
                          keep ? LongPath(local_backup.wstring()).c_str() : nullptr,
                          REPLACEFILE_IGNORE_MERGE_ERRORS | REPLACEFILE_IGNORE_ACL_ERRORS, nullptr, nullptr)) {
            const DWORD error = GetLastError();
            return fail(Status::IoError, error == ERROR_SHARING_VIOLATION || error == ERROR_UNABLE_TO_REMOVE_REPLACED
                ? "The archive is in use by another program"
                : "Cannot replace the archive (Win32 error " + std::to_string(error) + ")");
        }
        temp_file.clear();
        if (keep) {
            std::error_code ec;
            fs::create_directories(backup_dir, ec);
            const fs::path stored = fs::path(backup_dir) / (target.stem().wstring() + L"." + tick + target.extension().wstring());
            if (MoveFileExW(LongPath(local_backup.wstring()).c_str(), LongPath(stored.wstring()).c_str(),
                            MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                result.backup = stored.wstring();
            } else {
                SetFileAttributesW(LongPath(local_backup.wstring()).c_str(), FILE_ATTRIBUTE_HIDDEN);
                result.backup = local_backup.wstring();
            }
        }
        result.status = Status::Ok;
    } catch (const std::invalid_argument& error) {
        return fail(Status::InvalidInput, error.what());
    } catch (const std::exception& error) {
        return fail(Status::IoError, error.what());
    }
    return result;
}

void ShutdownWorkers() noexcept {}
} // namespace engine
