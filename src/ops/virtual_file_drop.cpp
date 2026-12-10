#include "virtual_file_drop.h"

#include "../common/path_utils.h"

#include <ole2.h>
#include <objbase.h>
#include <shldisp.h>
#include <shlguid.h>
#include <wrl/client.h>
#include <process.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace pulse::ops {
namespace {

using Microsoft::WRL::ComPtr;

constexpr DWORD kAllContentsMedia = TYMED_ISTREAM | TYMED_HGLOBAL | TYMED_ISTORAGE;
constexpr std::array<DWORD, 3> kSingleContentsMedia{TYMED_ISTREAM, TYMED_HGLOBAL, TYMED_ISTORAGE};
constexpr size_t kStreamChunkBytes = 64 * 1024;
constexpr DWORD kWriteFileMaxChunk = 32 * 1024 * 1024;
constexpr DWORD kApartmentStartWaitMs = 2000;

CLIPFORMAT FileContentsFormat() {
    static CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
    return cf;
}

bool IsAsciiAlpha(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

struct CloseHandleDeleter {
    void operator()(void* handle) const noexcept {
        if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
};
using Handle = std::unique_ptr<void, CloseHandleDeleter>;

struct StgMediumGuard {
    STGMEDIUM medium{};
    ~StgMediumGuard() {
        if (medium.tymed != TYMED_NULL) ReleaseStgMedium(&medium);
    }
    StgMediumGuard() = default;
    StgMediumGuard(const StgMediumGuard&) = delete;
    StgMediumGuard& operator=(const StgMediumGuard&) = delete;
};

struct GlobalLockGuard {
    HGLOBAL handle = nullptr;
    const void* ptr = nullptr;
    explicit GlobalLockGuard(HGLOBAL h) noexcept : handle(h), ptr(h ? GlobalLock(h) : nullptr) {}
    ~GlobalLockGuard() {
        if (handle && ptr) GlobalUnlock(handle);
    }
    GlobalLockGuard(const GlobalLockGuard&) = delete;
    GlobalLockGuard& operator=(const GlobalLockGuard&) = delete;
};

std::wstring ToPlainPath(std::wstring_view raw) {
    std::wstring plain = path::StripExtendedPathPrefix(raw);
    for (wchar_t& c : plain) {
        if (c == L'/') c = L'\\';
    }
    while (plain.size() > 3 && plain.back() == L'\\') plain.pop_back();
    if (plain.size() == 2 && IsAsciiAlpha(plain[0]) && plain[1] == L':') {
        plain.push_back(L'\\');
    }
    return plain;
}

bool IsValidPhysicalDirectoryPath(std::wstring_view plain) noexcept {
    if (plain.size() >= 3 && IsAsciiAlpha(plain[0]) && plain[1] == L':' && plain[2] == L'\\') {
        return true;
    }
    if (plain.size() >= 5 && plain[0] == L'\\' && plain[1] == L'\\' && plain[2] != L'\\') {
        const size_t share_slash = plain.find(L'\\', 2);
        if (share_slash == std::wstring_view::npos || share_slash <= 2) return false;
        const std::wstring_view server = plain.substr(2, share_slash - 2);
        if (server == L"." || server == L"..") return false;
        return share_slash + 1 < plain.size() && plain[share_slash + 1] != L'\\';
    }
    return false;
}

std::wstring ToExtendedPath(std::wstring_view plain) {
    if (plain.starts_with(L"\\\\?\\")) return std::wstring(plain);
    if (plain.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + std::wstring(plain.substr(2));
    if (plain.size() >= 3 && IsAsciiAlpha(plain[0]) && plain[1] == L':' && plain[2] == L'\\') {
        return L"\\\\?\\" + std::wstring(plain);
    }
    return std::wstring(plain);
}

std::wstring JoinPlainPath(const std::wstring& base, std::wstring_view rel) {
    if (base.empty()) return std::wstring(rel);
    if (rel.empty()) return base;
    if (base.back() == L'\\') return base + std::wstring(rel);
    return base + L"\\" + std::wstring(rel);
}

std::wstring ParentPlainPath(std::wstring_view plain) {
    if (plain.size() <= 3 && plain.size() >= 2 && plain[1] == L':') return {};
    if (plain.starts_with(L"\\\\")) {
        const size_t share_slash = plain.find(L'\\', 2);
        if (share_slash == std::wstring_view::npos) return {};
        const size_t next_slash = plain.find(L'\\', share_slash + 1);
        if (next_slash == std::wstring_view::npos) return {}; // \\server\share root
    }
    const size_t slash = plain.find_last_of(L'\\');
    if (slash == std::wstring_view::npos) return {};
    if (slash == 2 && IsAsciiAlpha(plain[0]) && plain[1] == L':') {
        return std::wstring(plain.substr(0, 3));
    }
    return std::wstring(plain.substr(0, slash));
}

bool EnsureDirectoryTree(const std::wstring& plain_dir, DWORD* last_error = nullptr) {
    if (plain_dir.empty()) {
        if (last_error) *last_error = ERROR_INVALID_PARAMETER;
        return false;
    }
    const std::wstring ext = ToExtendedPath(plain_dir);
    const DWORD existing = GetFileAttributesW(ext.c_str());
    if (existing != INVALID_FILE_ATTRIBUTES) {
        if ((existing & FILE_ATTRIBUTE_DIRECTORY) != 0) return true;
        if (last_error) *last_error = ERROR_ALREADY_EXISTS;
        return false;
    }
    const std::wstring parent = ParentPlainPath(plain_dir);
    if (!parent.empty() && parent != plain_dir) {
        if (!EnsureDirectoryTree(parent, last_error)) return false;
    }
    if (CreateDirectoryW(ext.c_str(), nullptr)) return true;
    const DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        const DWORD attrs = GetFileAttributesW(ext.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return true;
    }
    if (last_error) *last_error = err;
    return false;
}

template <typename TakenFn>
std::wstring KeepBothName(const std::wstring& name, bool directory, TakenFn&& taken) {
    std::wstring stem = name;
    std::wstring extension;
    if (!directory) {
        const size_t dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0) {
            stem = name.substr(0, dot);
            extension = name.substr(dot);
        }
    }
    for (unsigned index = 2; index < 10000; ++index) {
        std::wstring candidate = stem + L" (" + std::to_wstring(index) + L")" + extension;
        if (!taken(candidate)) return candidate;
    }
    return stem + L" (" + std::to_wstring(GetTickCount64()) + L")" + extension;
}

bool WriteAllBytes(HANDLE file, const BYTE* data, size_t size, DWORD* last_error) {
    size_t offset = 0;
    while (offset < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, kWriteFileMaxChunk));
        DWORD written = 0;
        if (!WriteFile(file, data + offset, chunk, &written, nullptr) || written == 0) {
            if (last_error) *last_error = GetLastError();
            return false;
        }
        offset += written;
    }
    return true;
}

HRESULT AcquireFileContents(IDataObject* source, CLIPFORMAT cf_contents, LONG descriptor_index,
                            StgMediumGuard& out) {
    FORMATETC combined{cf_contents, nullptr, DVASPECT_CONTENT, descriptor_index, kAllContentsMedia};
    HRESULT hr = source->GetData(&combined, &out.medium);
    if (SUCCEEDED(hr) && out.medium.tymed != TYMED_NULL) return S_OK;
    if (out.medium.tymed != TYMED_NULL) {
        ReleaseStgMedium(&out.medium);
        out.medium = {};
    }

    for (const DWORD media : kSingleContentsMedia) {
        FORMATETC single{cf_contents, nullptr, DVASPECT_CONTENT, descriptor_index, media};
        hr = source->GetData(&single, &out.medium);
        if (SUCCEEDED(hr) && out.medium.tymed != TYMED_NULL) return S_OK;
        if (out.medium.tymed != TYMED_NULL) {
            ReleaseStgMedium(&out.medium);
            out.medium = {};
        }
    }
    return FAILED(hr) ? hr : DV_E_TYMED;
}

bool WriteStreamToFile(IStream* stream, const std::wstring& target_plain,
                       const VirtualDropItem& item, std::wstring* error_out) {
    if (!stream) {
        if (error_out) *error_out = L"null IStream";
        return false;
    }
    if (item.rewind_stream) {
        LARGE_INTEGER zero{};
        if (stream->Seek(zero, STREAM_SEEK_SET, nullptr) != S_OK) {
            if (error_out) *error_out = L"IStream::Seek failed";
            return false;
        }
    }
    const std::wstring ext = ToExtendedPath(target_plain);
    Handle file(CreateFileW(ext.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file || file.get() == INVALID_HANDLE_VALUE) {
        if (error_out) *error_out = L"CreateFileW failed (" + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    std::vector<BYTE> buffer(kStreamChunkBytes);
    uint64_t total = 0;
    for (;;) {
        ULONG bytes_read = 0;
        const HRESULT hr = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &bytes_read);
        if (FAILED(hr)) {
            file.reset();
            DeleteFileW(ext.c_str());
            if (error_out) *error_out = L"IStream::Read failed";
            return false;
        }
        if (bytes_read == 0) break;
        total += bytes_read;
        if (item.rewind_stream && item.has_size && total > item.file_size) break;
        DWORD write_err = ERROR_SUCCESS;
        if (!WriteAllBytes(file.get(), buffer.data(), bytes_read, &write_err)) {
            file.reset();
            DeleteFileW(ext.c_str());
            if (error_out) *error_out = L"WriteFile failed (" + std::to_wstring(write_err) + L")";
            return false;
        }
    }
    if (item.rewind_stream && item.has_size && total != item.file_size) {
        file.reset();
        DeleteFileW(ext.c_str());
        if (error_out) *error_out = L"virtual stream length does not match descriptor";
        return false;
    }
    if (item.has_write_time) {
        SetFileTime(file.get(), nullptr, nullptr, &item.last_write_time);
    }
    return true;
}

bool WriteHGlobalToFile(HGLOBAL hglobal, const VirtualDropItem& item,
                        const std::wstring& target_plain, std::wstring* error_out) {
    if (!hglobal) {
        if (error_out) *error_out = L"null HGLOBAL";
        return false;
    }
    const SIZE_T alloc_size = GlobalSize(hglobal);
    const size_t write_size = (item.has_size && item.file_size <= static_cast<uint64_t>(alloc_size))
        ? static_cast<size_t>(item.file_size)
        : static_cast<size_t>(alloc_size);

    const std::wstring ext = ToExtendedPath(target_plain);
    Handle file(CreateFileW(ext.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file || file.get() == INVALID_HANDLE_VALUE) {
        if (error_out) *error_out = L"CreateFileW failed (" + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    if (write_size > 0) {
        GlobalLockGuard locked(hglobal);
        if (!locked.ptr) {
            file.reset();
            DeleteFileW(ext.c_str());
            if (error_out) *error_out = L"GlobalLock failed";
            return false;
        }
        DWORD write_err = ERROR_SUCCESS;
        if (!WriteAllBytes(file.get(), static_cast<const BYTE*>(locked.ptr), write_size, &write_err)) {
            file.reset();
            DeleteFileW(ext.c_str());
            if (error_out) *error_out = L"WriteFile failed (" + std::to_wstring(write_err) + L")";
            return false;
        }
    }
    if (item.has_write_time) {
        SetFileTime(file.get(), nullptr, nullptr, &item.last_write_time);
    }
    return true;
}

bool WriteStorageToFile(IStorage* storage, const VirtualDropItem& item,
                        const std::wstring& target_plain, std::wstring* error_out) {
    if (!storage) {
        if (error_out) *error_out = L"null IStorage";
        return false;
    }
    const std::wstring ext = ToExtendedPath(target_plain);
    if (GetFileAttributesW(ext.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (error_out) *error_out = L"target already exists";
        return false;
    }
    const std::wstring stg_path = (target_plain.size() < MAX_PATH) ? target_plain : ext;
    ComPtr<IStorage> dst;
    HRESULT hr = StgCreateStorageEx(
        stg_path.c_str(),
        STGM_FAILIFTHERE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE,
        STGFMT_DOCFILE,
        0,
        nullptr,
        nullptr,
        IID_IStorage,
        reinterpret_cast<void**>(dst.GetAddressOf()));
    if (FAILED(hr) || !dst) {
        if (error_out) *error_out = L"StgCreateStorageEx failed";
        return false;
    }
    hr = storage->CopyTo(0, nullptr, nullptr, dst.Get());
    if (SUCCEEDED(hr)) {
        hr = dst->Commit(STGC_DEFAULT);
    }
    dst.Reset();
    if (FAILED(hr)) {
        DeleteFileW(ext.c_str());
        if (error_out) *error_out = L"IStorage::CopyTo failed";
        return false;
    }
    if (item.has_write_time) {
        Handle file(CreateFileW(ext.c_str(), FILE_WRITE_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (file && file.get() != INVALID_HANDLE_VALUE) {
            SetFileTime(file.get(), nullptr, nullptr, &item.last_write_time);
        }
    }
    return true;
}

void ApplyDirectoryWriteTime(const std::wstring& plain_dir, const FILETIME& write_time) noexcept {
    const std::wstring ext = ToExtendedPath(plain_dir);
    Handle dir(CreateFileW(ext.c_str(), FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (dir && dir.get() != INVALID_HANDLE_VALUE) {
        SetFileTime(dir.get(), nullptr, nullptr, &write_time);
    }
}

struct AsyncDropJob {
    std::wstring destination;
    std::vector<VirtualDropItem> items;
    std::function<void(bool ok, std::vector<std::wstring> top_level)> on_complete;
    Handle ready;
    Handle submitted;
    HRESULT initialize = E_UNEXPECTED;
    IStream* packet = nullptr; // Marshaled IDataObject* transferred to worker STA.
    bool source_async_started = false;
};

unsigned __stdcall RunAsyncVirtualDrop(void* context) noexcept {
    std::unique_ptr<std::shared_ptr<AsyncDropJob>> arg(static_cast<std::shared_ptr<AsyncDropJob>*>(context));
    const auto job = std::move(*arg);
    arg.reset();

    const HRESULT init = OleInitialize(nullptr);
    job->initialize = init;
    SetEvent(job->ready.get());
    if (FAILED(init)) return 0;

    struct Apartment {
        ~Apartment() { OleUninitialize(); }
    } apartment;

    if (WaitForSingleObject(job->submitted.get(), INFINITE) != WAIT_OBJECT_0 || !job->packet) {
        return 0;
    }

    ComPtr<IDataObject> source;
    const HRESULT unmarshal_hr =
        CoGetInterfaceAndReleaseStream(std::exchange(job->packet, nullptr), IID_PPV_ARGS(&source));

    bool ok = false;
    std::vector<std::wstring> top_level;
    if (SUCCEEDED(unmarshal_hr) && source) {
        try {
            ok = ExtractVirtualFileDropSync(source.Get(), std::move(job->items), job->destination,
                                            &top_level, nullptr);
        } catch (...) {
            ok = false;
            top_level.clear();
        }
        if (job->source_async_started) {
            ComPtr<IDataObjectAsyncCapability> async;
            if (SUCCEEDED(source.As(&async)) && async) {
                async->EndOperation(ok ? S_OK : E_FAIL, nullptr,
                                    ok ? DROPEFFECT_COPY : DROPEFFECT_NONE);
            }
        }
    }

    if (job->on_complete) {
        try {
            job->on_complete(ok, std::move(top_level));
        } catch (...) {
        }
    }
    return 0;
}

} // namespace

bool ExtractVirtualFileDropSync(IDataObject* source,
                                std::vector<VirtualDropItem> items,
                                const std::wstring& destination,
                                std::vector<std::wstring>* created_top_paths,
                                std::wstring* error_out) {
    if (created_top_paths) created_top_paths->clear();
    if (error_out) error_out->clear();

    if (!source || destination.empty() || !ValidateVirtualDropTree(items)) {
        if (error_out) *error_out = L"invalid virtual drop arguments";
        return false;
    }

    const std::wstring dest_plain = ToPlainPath(destination);
    if (!IsValidPhysicalDirectoryPath(dest_plain)) {
        if (error_out) *error_out = L"destination is not a physical directory";
        return false;
    }

    DWORD dir_err = ERROR_SUCCESS;
    if (!EnsureDirectoryTree(dest_plain, &dir_err)) {
        if (error_out) *error_out = L"failed to create destination (" + std::to_wstring(dir_err) + L")";
        return false;
    }

    const CLIPFORMAT cf_contents = FileContentsFormat();
    if (!cf_contents) {
        if (error_out) *error_out = L"failed to register CFSTR_FILECONTENTS";
        return false;
    }

    // Collect distinct top-level segments in deterministic first-appearance order.
    struct TopEntry {
        std::wstring key;
        std::wstring original_name;
        bool is_dir = false;
    };
    std::vector<TopEntry> ordered_tops;
    std::unordered_map<std::wstring, size_t> top_index_by_key;
    std::unordered_set<std::wstring> batch_keys;
    for (const auto& item : items) {
        const size_t slash = item.relative_path.find(L'\\');
        const bool has_children = (slash != std::wstring::npos);
        const std::wstring top_name = has_children ? item.relative_path.substr(0, slash) : item.relative_path;
        const bool top_is_dir = has_children || item.is_dir;
        const std::wstring key = FoldVirtualPathKey(top_name);
        const auto it = top_index_by_key.find(key);
        if (it == top_index_by_key.end()) {
            top_index_by_key.emplace(key, ordered_tops.size());
            batch_keys.insert(key);
            ordered_tops.push_back({key, top_name, top_is_dir});
        } else if (top_is_dir) {
            ordered_tops[it->second].is_dir = true;
        }
    }

    // Resolve top-level collisions against destination using Pulse KeepBoth naming.
    std::unordered_map<std::wstring, std::wstring> top_remap;
    top_remap.reserve(ordered_tops.size());
    std::unordered_set<std::wstring> assigned_keys;
    assigned_keys.reserve(ordered_tops.size());
    std::vector<std::wstring> final_top_paths;
    final_top_paths.reserve(ordered_tops.size());

    auto exists_in_dest = [&](const std::wstring& candidate) -> bool {
        const std::wstring full = ToExtendedPath(JoinPlainPath(dest_plain, candidate));
        return GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES;
    };

    for (const auto& top : ordered_tops) {
        std::wstring final_name = top.original_name;
        if (assigned_keys.count(top.key) != 0 || exists_in_dest(final_name)) {
            final_name = KeepBothName(top.original_name, top.is_dir, [&](const std::wstring& candidate) {
                const std::wstring cand_key = FoldVirtualPathKey(candidate);
                return assigned_keys.count(cand_key) != 0 ||
                       batch_keys.count(cand_key) != 0 ||
                       exists_in_dest(candidate);
            });
        }
        assigned_keys.insert(FoldVirtualPathKey(final_name));
        top_remap.emplace(top.key, final_name);
        final_top_paths.push_back(JoinPlainPath(dest_plain, final_name));
    }

    std::vector<std::pair<std::wstring, FILETIME>> dir_write_times;

    for (const auto& item : items) {
        const size_t slash = item.relative_path.find(L'\\');
        const std::wstring top_name = (slash == std::wstring::npos)
            ? item.relative_path : item.relative_path.substr(0, slash);
        const auto remap_it = top_remap.find(FoldVirtualPathKey(top_name));
        const std::wstring& mapped_top = (remap_it != top_remap.end()) ? remap_it->second : top_name;
        const std::wstring remapped_rel = (slash == std::wstring::npos)
            ? mapped_top : (mapped_top + item.relative_path.substr(slash));
        const std::wstring target_plain = JoinPlainPath(dest_plain, remapped_rel);

        if (item.is_dir) {
            // Directories must NEVER call GetData(CFSTR_FILECONTENTS) (zipfldr returns E_FAIL).
            DWORD mk_err = ERROR_SUCCESS;
            if (!EnsureDirectoryTree(target_plain, &mk_err)) {
                if (error_out) *error_out = L"CreateDirectoryW failed (" + std::to_wstring(mk_err) + L")";
                return false;
            }
            if (item.has_write_time) {
                dir_write_times.emplace_back(target_plain, item.last_write_time);
            }
            continue;
        }

        const std::wstring parent_plain = ParentPlainPath(target_plain);
        if (!parent_plain.empty()) {
            DWORD mk_err = ERROR_SUCCESS;
            if (!EnsureDirectoryTree(parent_plain, &mk_err)) {
                if (error_out) *error_out = L"CreateDirectoryW parent failed (" + std::to_wstring(mk_err) + L")";
                return false;
            }
        }

        StgMediumGuard contents;
        const HRESULT hr = AcquireFileContents(source, cf_contents, item.descriptor_index, contents);
        if (FAILED(hr)) {
            if (error_out) *error_out = L"GetData(CFSTR_FILECONTENTS) failed";
            return false;
        }

        // Dispatch strictly on the actual returned medium.tymed (sources like zipfldr
        // may return TYMED_ISTREAM even when another medium was probed).
        bool written = false;
        switch (contents.medium.tymed) {
        case TYMED_ISTREAM:
            written = WriteStreamToFile(contents.medium.pstm, target_plain, item, error_out);
            break;
        case TYMED_HGLOBAL:
            written = WriteHGlobalToFile(contents.medium.hGlobal, item, target_plain, error_out);
            break;
        case TYMED_ISTORAGE:
            written = WriteStorageToFile(contents.medium.pstg, item, target_plain, error_out);
            break;
        default:
            if (error_out) *error_out = L"unsupported CFSTR_FILECONTENTS tymed";
            written = false;
            break;
        }
        if (!written) return false;
    }

    // Apply directory mtimes bottom-up after child creation finishes.
    for (auto it = dir_write_times.rbegin(); it != dir_write_times.rend(); ++it) {
        ApplyDirectoryWriteTime(it->first, it->second);
    }

    if (created_top_paths) *created_top_paths = std::move(final_top_paths);
    return true;
}

bool QueueVirtualFileDrop(std::wstring destination,
                          IDataObject* source,
                          std::vector<VirtualDropItem> items,
                          std::function<void(bool ok, std::vector<std::wstring> top_level)> on_complete) {
    if (!source || destination.empty() || !ValidateVirtualDropTree(items)) return false;

    BOOL async_mode = FALSE;
    ComPtr<IDataObjectAsyncCapability> async;
    const bool supports_async =
        SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&async))) &&
        async &&
        async->GetAsyncMode(&async_mode) == S_OK &&
        async_mode != FALSE;

    if (!supports_async) {
        // Synchronous source: extract completely before Drop returns so the
        // source never tears down streams/buffers while we are still reading.
        std::vector<std::wstring> top_level;
        const bool ok = ExtractVirtualFileDropSync(source, std::move(items), destination,
                                                   &top_level, nullptr);
        if (on_complete) on_complete(ok, std::move(top_level));
        return ok;
    }

    try {
        auto job = std::make_shared<AsyncDropJob>();
        job->destination = std::move(destination);
        job->items = std::move(items);
        job->on_complete = std::move(on_complete);
        job->ready.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        job->submitted.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!job->ready || !job->submitted) return false;

        auto* argument = new std::shared_ptr<AsyncDropJob>(job);
        Handle thread(reinterpret_cast<HANDLE>(
            _beginthreadex(nullptr, 0, RunAsyncVirtualDrop, argument, 0, nullptr)));
        if (!thread) {
            delete argument;
            return false;
        }
        struct Publish {
            HANDLE event;
            ~Publish() { SetEvent(event); }
        } publish{job->submitted.get()};

        const DWORD wait = WaitForSingleObject(job->ready.get(), kApartmentStartWaitMs);
        if (wait != WAIT_OBJECT_0 || FAILED(job->initialize)) return false;

        ComPtr<IStream> packet;
        const HRESULT marshal_hr = CoMarshalInterThreadInterfaceInStream(IID_IDataObject, source, &packet);
        if (FAILED(marshal_hr)) return false;

        const HRESULT start_hr = async->StartOperation(nullptr);
        if (FAILED(start_hr)) {
            CoReleaseMarshalData(packet.Get());
            return false;
        }
        job->source_async_started = true;
        job->packet = packet.Detach();
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

} // namespace pulse::ops
