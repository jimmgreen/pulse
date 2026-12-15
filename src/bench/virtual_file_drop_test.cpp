// virtual_file_drop_test.cpp — Unit and real Win11 zipfldr.dll COM integration
// tests for VirtualDropItem path safety, archiver_temp matchers,
// HasVirtualFileDropFormat/ReadVirtualFileDrop, and ExtractVirtualFileDropSync
// / QueueVirtualFileDrop.
#include "../common/archiver_temp.h"
#include "../common/virtual_drop_item.h"
#include "../ops/virtual_file_drop.h"
#include "../ui/drag_drop.h"

#include <windows.h>
#include <ole2.h>
#include <objbase.h>
#include <objidl.h>
#include <shldisp.h>
#include <shlguid.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fsys = std::filesystem;
using Microsoft::WRL::ComPtr;

namespace {

int g_passed = 0;
int g_failed = 0;

void Check(bool condition, const wchar_t* name) {
    ++(condition ? g_passed : g_failed);
    wprintf(L"[%s] %s\n", condition ? L"PASS" : L"FAIL", name);
}

std::string ReadFileBytes(const fsys::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void WriteFileBytes(const fsys::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void ForceRemove(const fsys::path& root) {
    std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator(root, ec);
         !ec && it != fsys::recursive_directory_iterator(); ++it) {
        SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    fsys::remove_all(root, ec);
}

CLIPFORMAT CfDescriptorW() {
    static CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    return cf;
}

CLIPFORMAT CfDescriptorA() {
    static CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORA));
    return cf;
}

CLIPFORMAT CfFileContents() {
    static CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
    return cf;
}

// Custom IStream that yields small chunks and returns S_FALSE WITH non-zero
// bytes_read on the final partial chunk, verifying stream drain semantics.
class ChunkedMemoryStream final : public IStream {
public:
    explicit ChunkedMemoryStream(std::string data, size_t max_chunk = 4096, bool at_end = false, bool seekable = false)
        : data_(std::move(data)), pos_(at_end ? data_.size() : 0), max_chunk_(max_chunk), seekable_(seekable) {}

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (riid == IID_IUnknown || riid == IID_ISequentialStream || riid == IID_IStream) {
            *out = static_cast<IStream*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&ref_)); }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = static_cast<ULONG>(InterlockedDecrement(&ref_));
        if (left == 0) delete this;
        return left;
    }

    IFACEMETHODIMP Read(void* pv, ULONG cb, ULONG* pcbRead) override {
        if (!pv && cb > 0) return STG_E_INVALIDPOINTER;
        const size_t remaining = (pos_ < data_.size()) ? (data_.size() - pos_) : 0;
        const size_t chunk_cap = (max_chunk_ > 0 && cb > max_chunk_) ? max_chunk_ : static_cast<size_t>(cb);
        const size_t to_read = (remaining < chunk_cap) ? remaining : chunk_cap;
        if (to_read > 0) {
            std::memcpy(pv, data_.data() + pos_, to_read);
            pos_ += to_read;
        }
        if (pcbRead) *pcbRead = static_cast<ULONG>(to_read);
        return (to_read < cb) ? S_FALSE : S_OK;
    }
    IFACEMETHODIMP Write(const void*, ULONG, ULONG*) override { return E_NOTIMPL; }
    IFACEMETHODIMP Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* where) override {
        if (!seekable_) return E_NOTIMPL;
        if (move.QuadPart || origin != STREAM_SEEK_SET) return STG_E_INVALIDFUNCTION;
        pos_ = 0;
        if (where) where->QuadPart = 0;
        return S_OK;
    }
    IFACEMETHODIMP SetSize(ULARGE_INTEGER) override { return E_NOTIMPL; }
    IFACEMETHODIMP CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    IFACEMETHODIMP Commit(DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP Revert() override { return E_NOTIMPL; }
    IFACEMETHODIMP LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP Stat(STATSTG*, DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP Clone(IStream**) override { return E_NOTIMPL; }

private:
    LONG ref_ = 1;
    std::string data_;
    size_t pos_ = 0;
    size_t max_chunk_ = 4096;
    bool seekable_ = false;
};

enum class MockMediumKind { Stream, HGlobal, Storage };

struct MockEntry {
    std::wstring name;
    bool is_dir = false;
    DWORD extra_attrs = 0;
    MockMediumKind medium = MockMediumKind::Stream;
    std::string payload;
    bool set_size = true;
    bool set_write_time = false;
    FILETIME write_time{};
    size_t hglobal_padding = 0;
    size_t stream_chunk = 4096;
};

class MockVirtualDataObject final : public IDataObject, public IDataObjectAsyncCapability {
public:
    std::vector<MockEntry> entries;
    bool ansi_only = false;
    bool repository_shape = false, stream_at_end = false, stream_seekable = true;
    bool no_repository_descriptor = false;
    int missing_stream_index = -1;
    int denied_get_index = -1;
    DWORD advertised_preference = 0;
    unsigned descriptor_reads = 0, stream_reads = 0;
    std::vector<std::wstring> hdrop_names;
    bool expose_async_iface = false;
    BOOL async_mode = FALSE;
    bool reject_combined_tymed = false;
    bool always_return_stream = false;
    std::atomic<bool> destroyed{false};
    std::atomic<int> destroyed_accesses{0};
    std::atomic<int> dir_contents_calls{0};
    std::atomic<int> start_calls{0};
    std::atomic<int> end_calls{0};
    std::atomic<HRESULT> end_hr{E_UNEXPECTED};
    std::atomic<DWORD> end_effect{0};
    std::atomic<BOOL> in_operation{FALSE};

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *out = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        if (expose_async_iface && riid == IID_IDataObjectAsyncCapability) {
            *out = static_cast<IDataObjectAsyncCapability*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&ref_)); }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = static_cast<ULONG>(InterlockedDecrement(&ref_));
        if (left == 0) delete this;
        return left;
    }

    IFACEMETHODIMP QueryGetData(FORMATETC* fmt) override {
        if (!fmt) return E_POINTER;
        if (fmt->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (repository_shape && fmt->cfFormat == RegisterClipboardFormatW(L"TSVN_SVNURL") &&
            (fmt->tymed & TYMED_HGLOBAL)) return S_OK;
        if (fmt->cfFormat == CfDescriptorW()) {
            if (no_repository_descriptor || ansi_only) return S_FALSE; // Mirrors zipfldr returning S_FALSE on unsupported format!
            return (fmt->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        }
        if (fmt->cfFormat == CfDescriptorA()) {
            return (ansi_only && (fmt->tymed & TYMED_HGLOBAL)) ? S_OK : S_FALSE;
        }
        if (fmt->cfFormat == CfFileContents()) {
            if (fmt->lindex < 0 || static_cast<size_t>(fmt->lindex) >= entries.size()) return DV_E_LINDEX;
            if (fmt->lindex == missing_stream_index) return DV_E_LINDEX;
            if (reject_combined_tymed && (fmt->tymed & (fmt->tymed - 1)) != 0) return DV_E_TYMED;
            const auto& e = entries[static_cast<size_t>(fmt->lindex)];
            if (e.is_dir) return S_OK; // Like zipfldr: QueryGetData says S_OK, GetData returns E_FAIL
            const DWORD offered = OfferedTymed(e.medium);
            return (fmt->tymed & offered) ? S_OK : DV_E_TYMED;
        }
        return DV_E_FORMATETC;
    }

    IFACEMETHODIMP GetData(FORMATETC* fmt, STGMEDIUM* out) override {
        if (!fmt || !out) return E_POINTER;
        *out = {};
        if (destroyed.load()) {
            ++destroyed_accesses;
            return E_FAIL;
        }
        if (advertised_preference && fmt->cfFormat == RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT) &&
            (fmt->tymed & TYMED_HGLOBAL)) {
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
            DWORD* value = static_cast<DWORD*>(h ? GlobalLock(h) : nullptr);
            if (!value) { if (h) GlobalFree(h); return E_OUTOFMEMORY; }
            *value = advertised_preference;
            GlobalUnlock(h);
            out->tymed = TYMED_HGLOBAL; out->hGlobal = h;
            return S_OK;
        }
        // The repository provider contradicts QueryGetData(CF_HDROP):
        // GetData nevertheless materializes a DROPFILES array of URLs.
        if (fmt->cfFormat == CF_HDROP && !hdrop_names.empty() && (fmt->tymed & TYMED_HGLOBAL)) {
            size_t chars = 1;
            for (const auto& name : hdrop_names) chars += name.size() + 1;
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * sizeof(wchar_t));
            auto* header = static_cast<DROPFILES*>(h ? GlobalLock(h) : nullptr);
            if (!header) { if (h) GlobalFree(h); return E_OUTOFMEMORY; }
            header->pFiles = sizeof(DROPFILES); header->fWide = TRUE;
            auto* names = reinterpret_cast<wchar_t*>(header + 1);
            for (const auto& name : hdrop_names) {
                std::copy(name.begin(), name.end(), names);
                names += name.size() + 1;
            }
            GlobalUnlock(h);
            out->tymed = TYMED_HGLOBAL; out->hGlobal = h;
            return S_OK;
        }
        if (fmt->cfFormat == CfDescriptorW()) {
            if (ansi_only) return DV_E_FORMATETC;
            if (!(fmt->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
            ++descriptor_reads;
            return RenderDescriptorW(*out);
        }
        if (fmt->cfFormat == CfDescriptorA()) {
            if (!ansi_only) return DV_E_FORMATETC;
            if (!(fmt->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
            return RenderDescriptorA(*out);
        }
        if (fmt->cfFormat == CfFileContents()) {
            if (fmt->lindex < 0 || static_cast<size_t>(fmt->lindex) >= entries.size()) return DV_E_LINDEX;
            const auto& e = entries[static_cast<size_t>(fmt->lindex)];
            if (e.is_dir) {
                ++dir_contents_calls;
                return E_FAIL;
            }
            if (fmt->lindex == missing_stream_index) return DV_E_LINDEX;
            if (reject_combined_tymed && (fmt->tymed & (fmt->tymed - 1)) != 0) return DV_E_TYMED;
            ++stream_reads;
            if (fmt->lindex == denied_get_index) return STG_E_ACCESSDENIED;
            if (always_return_stream) {
                out->tymed = TYMED_ISTREAM;
                out->pstm = new ChunkedMemoryStream(e.payload, e.stream_chunk, stream_at_end, repository_shape && stream_seekable);
                return S_OK;
            }
            const DWORD offered = OfferedTymed(e.medium);
            if (!(fmt->tymed & offered)) return DV_E_TYMED;
            return RenderContents(e, *out);
        }
        return DV_E_FORMATETC;
    }

    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

    // IDataObjectAsyncCapability
    IFACEMETHODIMP SetAsyncMode(BOOL fDoOpAsync) override {
        async_mode = fDoOpAsync;
        return S_OK;
    }
    IFACEMETHODIMP GetAsyncMode(BOOL* pfIsOpAsync) override {
        if (!pfIsOpAsync) return E_POINTER;
        *pfIsOpAsync = async_mode;
        return S_OK;
    }
    IFACEMETHODIMP StartOperation(IBindCtx*) override {
        ++start_calls;
        in_operation.store(TRUE);
        return S_OK;
    }
    IFACEMETHODIMP InOperation(BOOL* pfInAsyncOp) override {
        if (!pfInAsyncOp) return E_POINTER;
        *pfInAsyncOp = in_operation.load();
        return S_OK;
    }
    IFACEMETHODIMP EndOperation(HRESULT hResult, IBindCtx*, DWORD dwEffects) override {
        ++end_calls;
        end_hr.store(hResult);
        end_effect.store(dwEffects);
        in_operation.store(FALSE);
        return S_OK;
    }

private:
    static DWORD OfferedTymed(MockMediumKind kind) noexcept {
        switch (kind) {
        case MockMediumKind::Stream: return TYMED_ISTREAM;
        case MockMediumKind::HGlobal: return TYMED_HGLOBAL;
        case MockMediumKind::Storage: return TYMED_ISTORAGE;
        }
        return TYMED_ISTREAM;
    }

    HRESULT RenderDescriptorW(STGMEDIUM& out) const {
        const size_t bytes = offsetof(FILEGROUPDESCRIPTORW, fgd) + entries.size() * sizeof(FILEDESCRIPTORW);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!mem) return E_OUTOFMEMORY;
        auto* grp = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(mem));
        if (!grp) {
            GlobalFree(mem);
            return E_OUTOFMEMORY;
        }
        grp->cItems = static_cast<UINT>(entries.size());
        auto* dst = reinterpret_cast<FILEDESCRIPTORW*>(
            reinterpret_cast<BYTE*>(grp) + offsetof(FILEGROUPDESCRIPTORW, fgd));
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            auto& fd = dst[i];
            fd.dwFlags = FD_ATTRIBUTES | static_cast<DWORD>(FD_UNICODE);
            fd.dwFileAttributes = (e.is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL) | e.extra_attrs;
            if (e.set_size && !e.is_dir) {
                fd.dwFlags |= FD_FILESIZE;
                const uint64_t sz = repository_shape ? 0 : e.payload.size();
                fd.nFileSizeLow = static_cast<DWORD>(sz & 0xFFFFFFFFULL);
                fd.nFileSizeHigh = static_cast<DWORD>(sz >> 32);
            }
            if (e.set_write_time) {
                fd.dwFlags |= FD_WRITESTIME;
                fd.ftLastWriteTime = e.write_time;
            }
            wcsncpy_s(fd.cFileName, e.name.c_str(), _TRUNCATE);
        }
        GlobalUnlock(mem);
        out.tymed = TYMED_HGLOBAL;
        out.hGlobal = mem;
        return S_OK;
    }

    HRESULT RenderDescriptorA(STGMEDIUM& out) const {
        const size_t bytes = offsetof(FILEGROUPDESCRIPTORA, fgd) + entries.size() * sizeof(FILEDESCRIPTORA);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!mem) return E_OUTOFMEMORY;
        auto* grp = static_cast<FILEGROUPDESCRIPTORA*>(GlobalLock(mem));
        if (!grp) {
            GlobalFree(mem);
            return E_OUTOFMEMORY;
        }
        grp->cItems = static_cast<UINT>(entries.size());
        auto* dst = reinterpret_cast<FILEDESCRIPTORA*>(
            reinterpret_cast<BYTE*>(grp) + offsetof(FILEGROUPDESCRIPTORA, fgd));
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            auto& fd = dst[i];
            fd.dwFlags = FD_ATTRIBUTES;
            fd.dwFileAttributes = (e.is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL) | e.extra_attrs;
            if (e.set_size && !e.is_dir) {
                fd.dwFlags |= FD_FILESIZE;
                const uint64_t sz = repository_shape ? 0 : e.payload.size();
                fd.nFileSizeLow = static_cast<DWORD>(sz & 0xFFFFFFFFULL);
                fd.nFileSizeHigh = static_cast<DWORD>(sz >> 32);
            }
            if (e.set_write_time) {
                fd.dwFlags |= FD_WRITESTIME;
                fd.ftLastWriteTime = e.write_time;
            }
            WideCharToMultiByte(CP_ACP, 0, e.name.c_str(), -1, fd.cFileName, ARRAYSIZE(fd.cFileName), nullptr, nullptr);
        }
        GlobalUnlock(mem);
        out.tymed = TYMED_HGLOBAL;
        out.hGlobal = mem;
        return S_OK;
    }

    HRESULT RenderContents(const MockEntry& e, STGMEDIUM& out) {
        if (e.medium == MockMediumKind::Stream) {
            out.tymed = TYMED_ISTREAM;
            out.pstm = new ChunkedMemoryStream(e.payload, e.stream_chunk, stream_at_end, repository_shape && stream_seekable);
            return S_OK;
        }
        if (e.medium == MockMediumKind::HGlobal) {
            const size_t alloc_bytes = e.payload.size() + e.hglobal_padding;
            HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, alloc_bytes > 0 ? alloc_bytes : 1);
            if (!mem) return E_OUTOFMEMORY;
            if (alloc_bytes > 0) {
                auto* ptr = static_cast<BYTE*>(GlobalLock(mem));
                if (!ptr) {
                    GlobalFree(mem);
                    return E_OUTOFMEMORY;
                }
                if (!e.payload.empty()) std::memcpy(ptr, e.payload.data(), e.payload.size());
                if (e.hglobal_padding > 0) std::memset(ptr + e.payload.size(), 0xEE, e.hglobal_padding);
                GlobalUnlock(mem);
            }
            out.tymed = TYMED_HGLOBAL;
            out.hGlobal = mem;
            return S_OK;
        }
        // MockMediumKind::Storage: compound document containing stream "Payload".
        ComPtr<ILockBytes> lock_bytes;
        HRESULT hr = CreateILockBytesOnHGlobal(nullptr, TRUE, &lock_bytes);
        if (FAILED(hr)) return hr;
        ComPtr<IStorage> stg;
        hr = StgCreateDocfileOnILockBytes(lock_bytes.Get(),
                                          STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE,
                                          0, &stg);
        if (FAILED(hr)) return hr;
        ComPtr<IStream> stm;
        hr = stg->CreateStream(L"Payload", STGM_CREATE | STGM_WRITE | STGM_SHARE_EXCLUSIVE, 0, 0, &stm);
        if (FAILED(hr)) return hr;
        ULONG written = 0;
        hr = stm->Write(e.payload.data(), static_cast<ULONG>(e.payload.size()), &written);
        if (FAILED(hr)) return hr;
        hr = stg->Commit(STGC_DEFAULT);
        if (FAILED(hr)) return hr;
        out.tymed = TYMED_ISTORAGE;
        out.pstg = stg.Detach();
        return S_OK;
    }

    LONG ref_ = 1;
};

// Minimal IEEE 802.3 CRC-32 and stored-mode ZIP writer for real zipfldr.dll E2E tests.
uint32_t Crc32(const std::string& data) {
    uint32_t crc = 0xFFFFFFFFU;
    for (unsigned char b : data) {
        crc ^= b;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

void AppendLe16(std::string& out, uint16_t v) {
    out.push_back(static_cast<char>(v & 0xFFU));
    out.push_back(static_cast<char>((v >> 8) & 0xFFU));
}

void AppendLe32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFFU));
    out.push_back(static_cast<char>((v >> 8) & 0xFFU));
    out.push_back(static_cast<char>((v >> 16) & 0xFFU));
    out.push_back(static_cast<char>((v >> 24) & 0xFFU));
}

struct ZipSpecEntry {
    std::string name; // forward slashes; trailing '/' for directory
    std::string data;
    bool is_dir = false;
};

bool WriteStoredZip(const fsys::path& zip_path, const std::vector<ZipSpecEntry>& entries) {
    std::string buf;
    std::string central;
    const uint16_t dos_time = 0x0000;
    const uint16_t dos_date = 0x5821; // 2024-01-01

    for (const auto& e : entries) {
        const uint32_t local_offset = static_cast<uint32_t>(buf.size());
        const uint32_t crc = e.is_dir ? 0U : Crc32(e.data);
        const uint32_t sz = e.is_dir ? 0U : static_cast<uint32_t>(e.data.size());
        const uint16_t name_len = static_cast<uint16_t>(e.name.size());

        // Local file header
        AppendLe32(buf, 0x04034B50U);
        AppendLe16(buf, 20);
        AppendLe16(buf, 0);
        AppendLe16(buf, 0); // store
        AppendLe16(buf, dos_time);
        AppendLe16(buf, dos_date);
        AppendLe32(buf, crc);
        AppendLe32(buf, sz);
        AppendLe32(buf, sz);
        AppendLe16(buf, name_len);
        AppendLe16(buf, 0);
        buf.append(e.name);
        if (!e.is_dir) buf.append(e.data);

        // Central directory header
        AppendLe32(central, 0x02014B50U);
        AppendLe16(central, 20);
        AppendLe16(central, 20);
        AppendLe16(central, 0);
        AppendLe16(central, 0);
        AppendLe16(central, dos_time);
        AppendLe16(central, dos_date);
        AppendLe32(central, crc);
        AppendLe32(central, sz);
        AppendLe32(central, sz);
        AppendLe16(central, name_len);
        AppendLe16(central, 0);
        AppendLe16(central, 0);
        AppendLe16(central, 0);
        AppendLe16(central, 0);
        AppendLe32(central, e.is_dir ? 0x10U : 0x20U);
        AppendLe32(central, local_offset);
        central.append(e.name);
    }

    const uint32_t cd_offset = static_cast<uint32_t>(buf.size());
    const uint32_t cd_size = static_cast<uint32_t>(central.size());
    buf.append(central);

    // End of central directory record
    AppendLe32(buf, 0x06054B50U);
    AppendLe16(buf, 0);
    AppendLe16(buf, 0);
    AppendLe16(buf, static_cast<uint16_t>(entries.size()));
    AppendLe16(buf, static_cast<uint16_t>(entries.size()));
    AppendLe32(buf, cd_size);
    AppendLe32(buf, cd_offset);
    AppendLe16(buf, 0);

    WriteFileBytes(zip_path, buf);
    return fsys::exists(zip_path) && fsys::file_size(zip_path) == buf.size();
}

bool WaitWithStaPump(HANDLE event_handle, DWORD timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) return false;
        const DWORD left = static_cast<DWORD>(deadline - now);
        const DWORD wait = MsgWaitForMultipleObjects(1, &event_handle, FALSE, left, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0) return true;
        if (wait == WAIT_OBJECT_0 + 1) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            continue;
        }
        return false;
    }
}

void TestVirtualRelativePaths() {
    using namespace pulse;
    Check(NormalizeVirtualRelativePath(L"readme.txt", false) == L"readme.txt",
          L"flat virtual filename normalizes");
    Check(NormalizeVirtualRelativePath(L"dir/sub\\file.txt", false) == L"dir\\sub\\file.txt",
          L"nested slashes normalize to backslashes");
    Check(NormalizeVirtualRelativePath(L"dir/sub/", true) == L"dir\\sub",
          L"directory strips single trailing slash");
    Check(NormalizeVirtualRelativePath(L"中文目录/测试 (1).pdf", false) == L"中文目录\\测试 (1).pdf",
          L"unicode nested filename accepted");

    Check(NormalizeVirtualRelativePath(L"", false).empty(), L"empty path rejected");
    Check(NormalizeVirtualRelativePath(L"dir/sub/", false).empty(), L"file with trailing slash rejected");
    Check(NormalizeVirtualRelativePath(L"dir//sub", true).empty(), L"consecutive slashes rejected");
    Check(NormalizeVirtualRelativePath(L"/abs/file.txt", false).empty(), L"leading forward slash rejected");
    Check(NormalizeVirtualRelativePath(L"\\abs\\file.txt", false).empty(), L"leading backslash rejected");
    Check(NormalizeVirtualRelativePath(L"\\\\server\\share\\a.txt", false).empty(), L"UNC path rejected");
    Check(NormalizeVirtualRelativePath(L"C:\\a.txt", false).empty(), L"drive path rejected");
    Check(NormalizeVirtualRelativePath(L"C:a.txt", false).empty(), L"drive-relative path rejected");
    Check(NormalizeVirtualRelativePath(L"a\\b:stream", false).empty(), L"ADS colon rejected");
    Check(NormalizeVirtualRelativePath(L"../escape.txt", false).empty(), L"parent traversal rejected");
    Check(NormalizeVirtualRelativePath(L"a/../b.txt", false).empty(), L"inner parent traversal rejected");
    Check(NormalizeVirtualRelativePath(L"./a.txt", false).empty(), L"dot segment rejected");
    Check(NormalizeVirtualRelativePath(L"CON", false).empty(), L"reserved CON rejected");
    Check(NormalizeVirtualRelativePath(L"dir\\nul.txt", false).empty(), L"reserved nul.txt rejected");
    Check(NormalizeVirtualRelativePath(L"dir\\COM1\\a.txt", false).empty(), L"reserved dir segment COM1 rejected");
    Check(NormalizeVirtualRelativePath(L"dir\\trail.", false).empty(), L"trailing dot rejected");
    Check(NormalizeVirtualRelativePath(L"dir\\trail ", false).empty(), L"trailing space rejected");
    Check(NormalizeVirtualRelativePath(std::wstring_view(L"a\x01b.txt", 7), false).empty(),
          L"control char rejected");

    // Tree validation: valid orderings, duplicates, and ancestor-file conflicts.
    Check(ValidateVirtualDropTree({
              {0, L"dir", true},
              {1, L"dir\\a.txt", false},
          }),
          L"explicit dir followed by child validates");
    Check(ValidateVirtualDropTree({
              {0, L"dir\\a.txt", false},
              {1, L"dir", true},
          }),
          L"child followed by explicit parent dir validates");
    Check(!ValidateVirtualDropTree({
              {0, L"dir\\a.txt", false},
              {1, L"DIR\\A.TXT", false},
          }),
          L"case-insensitive duplicate virtual entry rejected");
    Check(!ValidateVirtualDropTree({
              {0, L"foo", false},
              {1, L"foo\\bar.txt", false},
          }),
          L"file colliding with child ancestor rejected");
    Check(!ValidateVirtualDropTree({
              {0, L"foo\\bar.txt", false},
              {1, L"foo", false},
          }),
          L"child ancestor colliding with later file rejected");
}

void TestArchiverTempMatchers(const fsys::path& root) {
    using namespace pulse::common;

    // Bandizip
    Check(IsBandizipTempPath(L"C:\\Users\\SS\\AppData\\Local\\Temp\\BNZ.7a3f1c2b\\a.txt"),
          L"Bandizip BNZ.<hex> temp path matches");
    Check(IsBandizipTempPath(L"D:\\Custom\\bnz.abcd\\sub\\x.bin"),
          L"Bandizip custom lowercase bnz.<4hex> matches");
    Check(!IsBandizipTempPath(L"C:\\Temp\\BNZ.123\\a.txt"),
          L"Bandizip rejects <4 hex digits");
    Check(!IsBandizipTempPath(L"C:\\Temp\\BNZ.123g\\a.txt"),
          L"Bandizip rejects non-hex segment");
    Check(!IsBandizipTempPath(L"C:\\Temp\\BNZ.7a3f1c2b"),
          L"Bandizip leaf folder itself is not matched as inside BNZ");

    // 7-Zip / NanaZip
    Check(Is7ZipTempPath(L"C:\\Temp\\7zE1A2B3C4D\\a.txt"),
          L"7-Zip 7zE8hex temp path matches");
    Check(Is7ZipTempPath(L"C:\\Temp\\7zO1a2b3c4d.tmp\\sub\\a.txt"),
          L"7-Zip 7zO with .tmp suffix matches");
    Check(Is7ZipTempPath(L"C:\\Temp\\7zE123456\\a.txt"),
          L"7-Zip 6-hex minimum matches");
    Check(!Is7ZipTempPath(L"C:\\Temp\\7zE12345\\a.txt"),
          L"7-Zip rejects 5-hex segment");
    Check(!Is7ZipTempPath(L"C:\\Temp\\7zX12345678\\a.txt"),
          L"7-Zip rejects non-E/O marker");
    Check(!Is7ZipTempPath(L"C:\\Temp\\7zE12345678.txt\\a.txt"),
          L"7-Zip rejects non-.tmp suffix");
    Check(Is7ZipPrePlaceholderDir(L"C:\\Temp\\7zE1A2B3C4D", L"C:\\Temp"),
          L"7-Zip pre-placeholder dir directly under %TEMP% matches");
    Check(!Is7ZipPrePlaceholderDir(L"C:\\Temp\\7zO1A2B3C4D", L"C:\\Temp"),
          L"7-Zip pre-placeholder rejects 7zO");
    Check(!Is7ZipPrePlaceholderDir(L"C:\\Work\\7zE1A2B3C4D", L"C:\\Temp"),
          L"7-Zip pre-placeholder rejects folder outside %TEMP%");
    Check(!Is7ZipPrePlaceholderDir(L"C:\\Temp\\7zE1A2B3C4D\\child", L"C:\\Temp"),
          L"7-Zip pre-placeholder rejects nested child");

    // WinRAR
    Check(IsWinRarTempPath(L"C:\\Temp\\Rar$DRa54096.31578.rartemp\\a.txt"),
          L"WinRAR Win11 .rartemp path matches");
    Check(IsWinRarTempPath(L"C:\\Temp\\Rar$DR01.123\\a.txt"),
          L"WinRAR classic Rar$DR01.123 matches");
    Check(IsWinRarTempPath(L"D:\\Custom\\Rar$DIa12.34\\sub\\b.txt"),
          L"WinRAR Rar$DI path matches");
    Check(IsWinRarTempPath(L"D:\\Custom\\Rar$EX9.0.rartemp\\c.txt"),
          L"WinRAR Rar$EX path matches");
    Check(!IsWinRarTempPath(L"C:\\Temp\\Rar$DRab12.34\\a.txt"),
          L"WinRAR rejects two prefix letters");
    Check(!IsWinRarTempPath(L"C:\\Temp\\Rar$XX12.34\\a.txt"),
          L"WinRAR rejects unknown mode");
    Check(!IsWinRarTempPath(L"C:\\Temp\\Rar$DR123\\a.txt"),
          L"WinRAR rejects missing dot-digits");

    // PeaZip
    Check(IsPeaZipTempPath(L"C:\\Temp\\peazip-tmp\\.pztmp\\.pdtmpAb12_-\\source\\a.txt"),
          L"PeaZip nested .pztmp/.pdtmp/source path matches");
    Check(IsPeaZipTempPath(L"D:\\Work\\peazip-tmp\\.ptmp123456\\a.txt"),
          L"PeaZip direct .ptmp child matches");
    Check(IsPeaZipTempPath(L"D:\\Work\\peazip-tmp\\.pstmpABCDEF\\a.txt"),
          L"PeaZip .pstmp child matches");
    Check(IsPeaZipTempPath(L"D:\\Work\\peazip-tmp\\.petmp012345\\a.txt"),
          L"PeaZip .petmp child matches");
    Check(!IsPeaZipTempPath(L"D:\\Work\\source\\a.txt"),
          L"PeaZip never matches bare source folder");
    Check(!IsPeaZipTempPath(L"D:\\Work\\peazip-tmp\\source\\a.txt"),
          L"PeaZip rejects peazip-tmp without .p*tmp run segment");
    Check(!IsPeaZipTempPath(L"D:\\Work\\.pdtmp123456\\a.txt"),
          L"PeaZip rejects .pdtmp without peazip-tmp parent");
    Check(!IsPeaZipTempPath(L"D:\\Work\\peazip-tmp\\.pdtmp12345\\a.txt"),
          L"PeaZip rejects <6 id chars");

    // Union & bare placeholder
    Check(IsArchiverTempPath(L"D:\\Custom\\Rar$DR01.123\\x.txt") &&
          !IsArchiverTempPath(L"D:\\Custom\\normal\\x.txt"),
          L"IsArchiverTempPath combines all four archivers without false positives");
    Check(IsBarePlaceholderFilename(L"readme.txt") && IsBarePlaceholderFilename(L"folder") &&
          !IsBarePlaceholderFilename(L"C:\\readme.txt") && !IsBarePlaceholderFilename(L"sub\\a.txt") &&
          !IsBarePlaceholderFilename(L"sub/a.txt") && !IsBarePlaceholderFilename(L"..") &&
          !IsBarePlaceholderFilename(L""),
          L"IsBarePlaceholderFilename detects WinRAR bare hover filenames");

    // Base dir, stage exclusion, effective temp root, missing disk probe
    Check(ArchiverTempBaseDir(L"D:\\Work\\BNZ.7a3f1c2b\\sub\\a.txt") == L"D:\\Work\\BNZ.7a3f1c2b",
          L"ArchiverTempBaseDir extracts Bandizip session folder");
    Check(ArchiverTempBaseDir(L"D:\\Work\\peazip-tmp\\.pztmp\\.pdtmpAb12_-\\source\\a.txt") ==
              L"D:\\Work\\peazip-tmp\\.pztmp\\.pdtmpAb12_-",
          L"ArchiverTempBaseDir extracts PeaZip run folder");
    const std::wstring fake_temp = L"C:\\Users\\Test\\Temp";
    const std::wstring fake_stage = L"C:\\Users\\Test\\Temp\\PulseDrop";
    Check(IsInsideStageRoot(L"C:\\Users\\Test\\Temp\\PulseDrop\\1-1-1\\BNZ.7a3f1c2b\\a.txt", fake_stage) &&
          !IsExternalTempPath(L"C:\\Users\\Test\\Temp\\PulseDrop\\1-1-1\\BNZ.7a3f1c2b\\a.txt", fake_temp, fake_stage),
          L"PulseDrop staged copy is excluded from external temp even with BNZ parent");
    Check(EffectiveTempRootForStage({L"C:\\Custom\\BNZ.7a3f1c2b\\a.txt"}, fake_temp, fake_stage, true) ==
              L"C:\\Custom\\BNZ.7a3f1c2b",
          L"same-volume custom archiver root selected for staging");
    Check(EffectiveTempRootForStage({L"Z:\\Custom\\BNZ.7a3f1c2b\\a.txt"}, fake_temp, fake_stage, true) == fake_temp &&
          EffectiveTempRootForStage({L"Z:\\Custom\\BNZ.7a3f1c2b\\a.txt"}, fake_temp, fake_stage, false) ==
              L"Z:\\Custom\\BNZ.7a3f1c2b",
          L"cross-volume custom root respects same_volume_only_for_custom flag");

    const fsys::path existing_file = root / L"present.txt";
    WriteFileBytes(existing_file, "ok");
    const fsys::path missing_dir_file = root / L"no_such_dir" / L"a.txt";
    const fsys::path missing_leaf_file = root / L"no_such_file.txt";
    Check(!IsPathMissingOnDisk(existing_file.wstring()) &&
          IsPathMissingOnDisk(missing_dir_file.wstring()) &&
          IsPathMissingOnDisk(missing_leaf_file.wstring()) &&
          AllPathsMissingOnDisk({missing_dir_file.wstring(), missing_leaf_file.wstring()}) &&
          !AllPathsMissingOnDisk({existing_file.wstring(), missing_leaf_file.wstring()}),
          L"IsPathMissingOnDisk and AllPathsMissingOnDisk distinguish missing vs existing");
}

void TestMockVirtualDrops(const fsys::path& root) {
    using namespace pulse;
    using namespace pulse::ops;
    using namespace pulse::ui;

    // 1. Unicode W descriptors: dirs + nested files + empty dir + all 3 TYMEDs + FILE_ATTRIBUTE_VIRTUAL + mtime.
    ComPtr<MockVirtualDataObject> mock;
    mock.Attach(new MockVirtualDataObject());
    FILETIME fixed_time{};
    SYSTEMTIME st{};
    st.wYear = 2025; st.wMonth = 6; st.wDay = 15; st.wHour = 10; st.wMinute = 30; st.wSecond = 0;
    SystemTimeToFileTime(&st, &fixed_time);

    const std::string big_stream_data(80 * 1024 + 37, 'S');
    mock->entries = {
        {L"folder", true, 0, MockMediumKind::Stream, "", false, true, fixed_time},
        {L"folder\\stream.bin", false, FILE_ATTRIBUTE_VIRTUAL, MockMediumKind::Stream, big_stream_data, true, true, fixed_time, 0, 5000},
        {L"folder\\hglobal.txt", false, FILE_ATTRIBUTE_VIRTUAL, MockMediumKind::HGlobal, "exact-hglobal", true, true, fixed_time, 19},
        {L"compound.msg", false, 0, MockMediumKind::Storage, "outlook-msg-bytes", false, true, fixed_time},
        {L"empty_dir\\", true, 0, MockMediumKind::Stream, "", false, false},
        {L"implicit\\deep\\leaf.txt", false, 0, MockMediumKind::Stream, "implicit-leaf", true, false, {}, 0, 5},
    };
    mock->reject_combined_tymed = true;

    Check(HasVirtualFileDropFormat(mock.Get()), L"HasVirtualFileDropFormat detects CFSTR_FILEDESCRIPTORW");
    std::vector<VirtualDropItem> items;
    Check(ReadVirtualFileDrop(mock.Get(), items) && items.size() == 6,
          L"ReadVirtualFileDrop parses W descriptors with dirs and nested paths");

    const fsys::path out1 = root / L"mock_unicode_out";
    std::vector<std::wstring> created1;
    std::wstring err1;
    Check(ExtractVirtualFileDropSync(mock.Get(), items, out1.wstring(), &created1, &err1),
          L"ExtractVirtualFileDropSync extracts all 3 TYMEDs + dirs + implicit parents");
    Check(mock->dir_contents_calls.load() == 0,
          L"directory items never call GetData(CFSTR_FILECONTENTS)");
    Check(ReadFileBytes(out1 / L"folder" / L"stream.bin") == big_stream_data,
          L"TYMED_ISTREAM >64KiB chunked S_FALSE stream matches byte-for-byte");
    Check(ReadFileBytes(out1 / L"folder" / L"hglobal.txt") == "exact-hglobal",
          L"TYMED_HGLOBAL respects FD_FILESIZE and trims HGLOBAL padding");
    Check(ReadFileBytes(out1 / L"implicit" / L"deep" / L"leaf.txt") == "implicit-leaf",
          L"implicit parent directories created automatically");
    Check(fsys::is_directory(out1 / L"empty_dir") && fsys::is_empty(out1 / L"empty_dir"),
          L"explicit empty directory created on disk");

    // Verify FILE_ATTRIBUTE_VIRTUAL is never passed through and write time is preserved.
    const DWORD stream_attrs = GetFileAttributesW((out1 / L"folder" / L"stream.bin").c_str());
    FILETIME disk_write_time{};
    HANDLE fh = CreateFileW((out1 / L"folder" / L"stream.bin").c_str(), GENERIC_READ,
                            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool got_time = fh != INVALID_HANDLE_VALUE && GetFileTime(fh, nullptr, nullptr, &disk_write_time) != 0;
    if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
    Check(stream_attrs != INVALID_FILE_ATTRIBUTES && (stream_attrs & FILE_ATTRIBUTE_VIRTUAL) == 0 &&
          got_time && CompareFileTime(&disk_write_time, &fixed_time) == 0,
          L"FILE_ATTRIBUTE_VIRTUAL stripped and last_write_time preserved");

    // Verify TYMED_ISTORAGE compound document payload.
    ComPtr<IStorage> opened_stg;
    std::string stg_payload;
    if (SUCCEEDED(StgOpenStorageEx((out1 / L"compound.msg").c_str(),
                                   STGM_READ | STGM_SHARE_DENY_WRITE, STGFMT_DOCFILE, 0,
                                   nullptr, nullptr, IID_IStorage,
                                   reinterpret_cast<void**>(opened_stg.GetAddressOf())))) {
        ComPtr<IStream> payload_stm;
        if (SUCCEEDED(opened_stg->OpenStream(L"Payload", nullptr,
                                             STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &payload_stm))) {
            char buf[64]{};
            ULONG read = 0;
            if (SUCCEEDED(payload_stm->Read(buf, sizeof(buf), &read))) {
                stg_payload.assign(buf, read);
            }
        }
    }
    Check(stg_payload == "outlook-msg-bytes",
          L"TYMED_ISTORAGE compound document preserves embedded stream");

    // 2. ANSI CFSTR_FILEDESCRIPTORA fallback (with S_FALSE for W descriptor).
    ComPtr<MockVirtualDataObject> ansi;
    ansi.Attach(new MockVirtualDataObject());
    ansi->ansi_only = true;
    ansi->entries = {
        {L"ansi_dir", true},
        {L"ansi_dir\\note.txt", false, 0, MockMediumKind::HGlobal, "ansi-payload"},
    };
    Check(HasVirtualFileDropFormat(ansi.Get()), L"HasVirtualFileDropFormat detects CFSTR_FILEDESCRIPTORA fallback");
    std::vector<VirtualDropItem> ansi_items;
    Check(ReadVirtualFileDrop(ansi.Get(), ansi_items) && ansi_items.size() == 2,
          L"ReadVirtualFileDrop reads CFSTR_FILEDESCRIPTORA when W returns S_FALSE");
    const fsys::path out_ansi = root / L"mock_ansi_out";
    Check(ExtractVirtualFileDropSync(ansi.Get(), ansi_items, out_ansi.wstring()) &&
          ReadFileBytes(out_ansi / L"ansi_dir" / L"note.txt") == "ansi-payload",
          L"ANSI virtual drop extracts nested file cleanly");

    // 3. 200-item batch (> legacy 128 cap).
    ComPtr<MockVirtualDataObject> batch;
    batch.Attach(new MockVirtualDataObject());
    batch->entries.reserve(200);
    for (int i = 0; i < 200; ++i) {
        batch->entries.push_back({
            L"bulk\\item_" + std::to_wstring(i) + L".txt",
            false, 0, MockMediumKind::HGlobal, "v" + std::to_string(i), true
        });
    }
    std::vector<VirtualDropItem> batch_items;
    const fsys::path out_batch = root / L"mock_batch_200";
    Check(ReadVirtualFileDrop(batch.Get(), batch_items) && batch_items.size() == 200 &&
          ExtractVirtualFileDropSync(batch.Get(), batch_items, out_batch.wstring()) &&
          ReadFileBytes(out_batch / L"bulk" / L"item_0.txt") == "v0" &&
          ReadFileBytes(out_batch / L"bulk" / L"item_199.txt") == "v199",
          L"200-item virtual drop exceeds legacy 128 limit");

    // 4. Top-level KeepBoth collision renaming (file + folder + batch-internal collision).
    const fsys::path out_col = root / L"mock_collision";
    fsys::create_directories(out_col / L"docs");
    WriteFileBytes(out_col / L"report.txt", "original-report");
    WriteFileBytes(out_col / L"docs" / L"existing.txt", "keep-existing");
    WriteFileBytes(out_col / L"a.txt", "disk-a");

    ComPtr<MockVirtualDataObject> col;
    col.Attach(new MockVirtualDataObject());
    col->entries = {
        {L"report.txt", false, 0, MockMediumKind::Stream, "new-report"},
        {L"docs", true},
        {L"docs\\inner.txt", false, 0, MockMediumKind::Stream, "nested-inner"},
        {L"docs\\sub\\deep.txt", false, 0, MockMediumKind::Stream, "nested-deep"},
        {L"a.txt", false, 0, MockMediumKind::Stream, "batch-a"},
        {L"a (2).txt", false, 0, MockMediumKind::Stream, "batch-a2"},
    };
    std::vector<VirtualDropItem> col_items;
    std::vector<std::wstring> col_tops;
    Check(ReadVirtualFileDrop(col.Get(), col_items) &&
          ExtractVirtualFileDropSync(col.Get(), col_items, out_col.wstring(), &col_tops),
          L"collision batch extracts without error");
    Check(ReadFileBytes(out_col / L"report.txt") == "original-report" &&
          ReadFileBytes(out_col / L"report (2).txt") == "new-report" &&
          ReadFileBytes(out_col / L"docs" / L"existing.txt") == "keep-existing" &&
          ReadFileBytes(out_col / L"docs (2)" / L"inner.txt") == "nested-inner" &&
          ReadFileBytes(out_col / L"docs (2)" / L"sub" / L"deep.txt") == "nested-deep" &&
          ReadFileBytes(out_col / L"a.txt") == "disk-a" &&
          ReadFileBytes(out_col / L"a (3).txt") == "batch-a" &&
          ReadFileBytes(out_col / L"a (2).txt") == "batch-a2",
          L"top-level KeepBoth collision renames files & remaps folders without overwriting");

    // 5. Synchronous source via QueueVirtualFileDrop (must finish before returning).
    ComPtr<MockVirtualDataObject> sync_src;
    sync_src.Attach(new MockVirtualDataObject());
    sync_src->expose_async_iface = true;
    sync_src->async_mode = FALSE;
    sync_src->entries = {{L"sync.txt", false, 0, MockMediumKind::Stream, "sync-bytes"}};
    std::vector<VirtualDropItem> sync_items;
    ReadVirtualFileDrop(sync_src.Get(), sync_items);
    const fsys::path out_sync = root / L"queue_sync";
    bool sync_cb_called = false;
    bool sync_cb_ok = false;
    const bool sync_queued = QueueVirtualFileDrop(
        out_sync.wstring(), sync_src.Get(), sync_items,
        [&](bool ok, std::vector<std::wstring>) {
            sync_cb_called = true;
            sync_cb_ok = ok;
        });
    sync_src->destroyed.store(true); // Simulate DoDragDrop immediately destroying sync source.
    Check(sync_queued && sync_cb_called && sync_cb_ok &&
          sync_src->start_calls.load() == 0 && sync_src->destroyed_accesses.load() == 0 &&
          ReadFileBytes(out_sync / L"sync.txt") == "sync-bytes",
          L"QueueVirtualFileDrop extracts synchronous source before returning");

    // 6. Asynchronous source via QueueVirtualFileDrop (IDataObjectAsyncCapability).
    ComPtr<MockVirtualDataObject> async_src;
    async_src.Attach(new MockVirtualDataObject());
    async_src->expose_async_iface = true;
    async_src->async_mode = VARIANT_TRUE;
    async_src->always_return_stream = true;
    async_src->entries = {{L"async\\file.txt", false, 0, MockMediumKind::Storage, "async-bytes"}};
    std::vector<VirtualDropItem> async_items;
    ReadVirtualFileDrop(async_src.Get(), async_items);
    const fsys::path out_async = root / L"queue_async";
    HANDLE done_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> async_cb_ok{false};
    std::vector<std::wstring> async_tops;
    const bool async_queued = QueueVirtualFileDrop(
        out_async.wstring(), async_src.Get(), async_items,
        [&](bool ok, std::vector<std::wstring> tops) {
            async_cb_ok.store(ok);
            async_tops = std::move(tops);
            SetEvent(done_ev);
        });
    const bool started_before_return = async_src->start_calls.load() == 1;
    const bool waited = async_queued && WaitWithStaPump(done_ev, 10000);
    CloseHandle(done_ev);
    Check(async_queued && started_before_return && waited && async_cb_ok.load() &&
          async_src->end_calls.load() == 1 &&
          async_src->end_hr.load() == S_OK &&
          async_src->end_effect.load() == DROPEFFECT_COPY &&
          ReadFileBytes(out_async / L"async" / L"file.txt") == "async-bytes" &&
          async_tops.size() == 1,
          L"QueueVirtualFileDrop runs StartOperation -> worker STA extract -> EndOperation for async source");
}

void TestRepositoryVirtualDrop(const fsys::path& root) {
    using namespace pulse::ui;
    using namespace pulse::ops;
    // Has a zip/XLSX signature, embedded NUL and multiple uneven stream reads.
    const std::string bytes = std::string("PK", 2) + char(3) + char(4) + std::string(4303, 'A') + char(0) + "end";
    FILETIME repository_time{};
    SYSTEMTIME historical{};
    historical.wYear = 2003; historical.wMonth = 2; historical.wDay = 10;
    SystemTimeToFileTime(&historical, &repository_time);
    const auto mod_in_window = [](const fsys::path& path, const FILETIME& before, const FILETIME& after) {
        WIN32_FILE_ATTRIBUTE_DATA stats{};
        return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &stats) &&
            CompareFileTime(&stats.ftLastWriteTime, &before) >= 0 &&
            CompareFileTime(&stats.ftLastWriteTime, &after) <= 0 &&
            CompareFileTime(&stats.ftCreationTime, &before) >= 0 &&
            CompareFileTime(&stats.ftCreationTime, &after) <= 0;
    };
    for (int mode = 0; mode < 16; ++mode) {
        const auto target_folder = root / (L"repository-" + std::to_wstring(mode));
        fsys::create_directories(target_folder);
        ComPtr<MockVirtualDataObject> data;
        data.Attach(new MockVirtualDataObject);
        data->repository_shape = mode < 14;
        data->stream_at_end = mode < 14;
        data->stream_seekable = mode != 6;
        data->no_repository_descriptor = mode == 2;
        data->hdrop_names = {L"https://svn.invalid/repo/Plan%20A.xlsx", L"svn+ssh://svn.invalid/repo/Summary.xlsx"};
        std::replace(data->hdrop_names[0].begin(), data->hdrop_names[0].end(), L'/', static_cast<wchar_t>(92));
        data->entries = {{L"Plan A.xlsx", false, 0, MockMediumKind::Stream, bytes},
                         {L"Summary.xlsx", false, 0, MockMediumKind::Stream, bytes}};
        if (mode == 13) {
            data->hdrop_names = {L"https://svn.invalid/repo/exports"};
            data->entries = {{L"exports", true, 0, MockMediumKind::Stream, "", false},
                             {L"exports\\nested", true, 0, MockMediumKind::Stream, "", false},
                             {L"exports\\nested\\Summary.xlsx", false, 0, MockMediumKind::Stream, bytes},
                             {L"exports\\empty.txt", false, 0, MockMediumKind::Stream, ""}};
        }
        if (mode == 14) data->hdrop_names.clear(); // ordinary virtual provider, same descriptor dates
        for (auto& item : data->entries) {
            item.set_write_time = true;
            item.write_time = repository_time;
        }
        if (mode == 3) data->entries.pop_back();            // Cannot silently copy half.
        if (mode == 4) data->missing_stream_index = 1;     // Missing capability on the second file.
        if (mode == 5) data->hdrop_names[0] = L"C:/synthetic/Plan A.xlsx"; // Mixed roots.
        if (mode == 8) data->hdrop_names[0] = L"https://svn.invalid/repo/Plan%2FA.xlsx";
        if (mode == 9) data->entries[0].name = L"Unrelated.xlsx";
        if (mode == 10) data->denied_get_index = 1;
        if (mode == 11) data->advertised_preference = DROPEFFECT_LINK;
        unsigned physical = 0, virtual_calls = 0;
        DropTargetCallbacks cb;
        cb.drag_over = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++physical; return DWORD(DROPEFFECT_COPY); };
        cb.drop = cb.drag_over;
        cb.virtual_drag_over = [](const auto&, POINT, DWORD, DWORD) { return DWORD(DROPEFFECT_COPY); };
        cb.virtual_drop = [&](const auto&, auto items, IDataObject* obj, POINT, DWORD, DWORD) {
            ++virtual_calls;
            return ExtractVirtualFileDropSync(obj, items, target_folder.wstring())
                ? DWORD(DROPEFFECT_COPY) : DWORD(DROPEFFECT_NONE);
        };
        auto* target = new WindowDropTarget(nullptr, std::move(cb));
        const DWORD keys = mode == 1 ? MK_SHIFT : mode == 7 ? MK_ALT : 0;
        const DWORD allowed = mode == 2 ? (DROPEFFECT_COPY | DROPEFFECT_MOVE) :
                              mode == 7 ? DROPEFFECT_LINK :
                              mode == 12 ? DROPEFFECT_MOVE : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
        DWORD enter = allowed, drop = allowed;
        target->DragEnter(data.Get(), keys, {}, &enter);
        if (mode != 14) Check(data->descriptor_reads == 0 && data->stream_reads == 0, L"repository hover never fetches descriptors or bytes");
        FILETIME before{}, after{};
        GetSystemTimeAsFileTime(&before);
        target->Drop(data.Get(), keys, {}, &drop);
        GetSystemTimeAsFileTime(&after);
        Check(!physical, L"repository path never reaches ordinary Windows file route");
        if (mode == 0) {
            Check(enter == DROPEFFECT_COPY && drop == DROPEFFECT_COPY && virtual_calls == 1 &&
                  data->descriptor_reads == 1 && data->stream_reads == 2 &&
                  ReadFileBytes(target_folder / L"Plan A.xlsx") == bytes &&
                  ReadFileBytes(target_folder / L"Summary.xlsx") == bytes,
                  L"repository CF_HDROP URLs switch to complete copy-only byte-identical streams from EOF");
            Check(mod_in_window(target_folder / L"Plan A.xlsx", before, after) &&
                  mod_in_window(target_folder / L"Summary.xlsx", before, after),
                  L"SVN files use local creation and write times from this drop");
        } else if (mode == 13) {
            const auto exported = target_folder / L"exports";
            const auto nested = exported / L"nested";
            Check(drop == DROPEFFECT_COPY && virtual_calls == 1 &&
                  ReadFileBytes(nested / L"Summary.xlsx") == bytes &&
                  fsys::is_regular_file(exported / L"empty.txt") && fsys::file_size(exported / L"empty.txt") == 0,
                  L"nested SVN export preserves stream contents and zero-byte files");
            Check(mod_in_window(exported, before, after) && mod_in_window(nested, before, after) &&
                  mod_in_window(nested / L"Summary.xlsx", before, after) &&
                  mod_in_window(exported / L"empty.txt", before, after),
                  L"SVN directory, nested file and empty file dates reflect this local drop");
        } else if (mode >= 14) {
            WIN32_FILE_ATTRIBUTE_DATA stats{};
            Check(drop == DROPEFFECT_COPY && virtual_calls == 1 &&
                  ReadFileBytes(target_folder / L"Plan A.xlsx") == bytes &&
                  GetFileAttributesExW((target_folder / L"Plan A.xlsx").c_str(), GetFileExInfoStandard, &stats) &&
                  CompareFileTime(&stats.ftLastWriteTime, &repository_time) == 0,
                  mode == 14 ? L"ordinary virtual Drop still writes exact data and preserves the descriptor date" : L"URL-shaped virtual Drop without TSVN marker also preserves the descriptor date");
        } else {
            if (mode == 10) {
                Check(drop == DROPEFFECT_NONE && virtual_calls == 1 &&
                      ReadFileBytes(target_folder / L"Plan A.xlsx") == bytes &&
                      !fsys::exists(target_folder / L"Summary.xlsx"),
                      L"provider refusing the second GetData is reported as failure, not a complete copy");
            } else
            Check(drop == DROPEFFECT_NONE && fsys::is_empty(target_folder),
                  L"incomplete, unseekable, malformed, mixed, or non-copy repository batch is not reported or written");
        }
        target->Release();
    }
}
void TestRealZipfldrComE2E(const fsys::path& root) {
    using namespace pulse;
    using namespace pulse::ops;
    using namespace pulse::ui;

    const fsys::path zip_path = root / L"real_zipfldr_fixture.zip";
    const bool wrote_zip = WriteStoredZip(zip_path, {
        {"hello.txt", "Hello from real Win11 zipfldr!", false},
        {"nested/", "", true},
        {"nested/sub/", "", true},
        {"nested/sub/deep.txt", "Deep nested zipfldr content 12345", false},
        {"empty_folder/", "", true},
    });
    Check(wrote_zip, L"real zipfldr fixture archive created");
    if (!wrote_zip) return;

    PIDLIST_ABSOLUTE pidl_zip = nullptr;
    HRESULT hr = SHParseDisplayName(zip_path.c_str(), nullptr, &pidl_zip, 0, nullptr);
    Check(SUCCEEDED(hr) && pidl_zip != nullptr, L"SHParseDisplayName binds real .zip");
    if (FAILED(hr) || !pidl_zip) return;

    struct PidlGuard {
        PIDLIST_ABSOLUTE pidl = nullptr;
        ~PidlGuard() { if (pidl) CoTaskMemFree(pidl); }
    } zip_pidl_guard{pidl_zip};

    ComPtr<IShellFolder> zip_folder;
    hr = SHBindToObject(nullptr, pidl_zip, nullptr, IID_PPV_ARGS(&zip_folder));
    Check(SUCCEEDED(hr) && zip_folder != nullptr, L"SHBindToObject opens real zipfldr IShellFolder");
    if (FAILED(hr) || !zip_folder) return;

    ComPtr<IEnumIDList> enumerator;
    hr = zip_folder->EnumObjects(nullptr, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN,
                                 &enumerator);
    Check(SUCCEEDED(hr) && enumerator != nullptr, L"zipfldr enumerates top-level archive items");
    if (FAILED(hr) || !enumerator) return;

    std::vector<PITEMID_CHILD> owned_children;
    struct ChildrenGuard {
        std::vector<PITEMID_CHILD>& list;
        ~ChildrenGuard() { for (auto* p : list) CoTaskMemFree(p); }
    } children_guard{owned_children};

    for (;;) {
        PITEMID_CHILD child = nullptr;
        ULONG fetched = 0;
        hr = enumerator->Next(1, &child, &fetched);
        if (hr != S_OK || fetched == 0 || !child) break;
        owned_children.push_back(child);
    }
    Check(owned_children.size() == 3, L"zipfldr returns 3 top-level items (hello.txt, nested, empty_folder)");
    if (owned_children.empty()) return;

    std::vector<PCUITEMID_CHILD> const_children(owned_children.begin(), owned_children.end());
    ComPtr<IDataObject> zip_data;
    hr = zip_folder->GetUIObjectOf(nullptr, static_cast<UINT>(const_children.size()),
                                   const_children.data(), IID_IDataObject, nullptr,
                                   reinterpret_cast<void**>(zip_data.GetAddressOf()));
    Check(SUCCEEDED(hr) && zip_data != nullptr, L"zipfldr GetUIObjectOf produces real IDataObject");
    if (FAILED(hr) || !zip_data) return;

    Check(HasVirtualFileDropFormat(zip_data.Get()), L"real zipfldr IDataObject reports virtual drop format");
    std::vector<VirtualDropItem> items;
    const bool read_ok = ReadVirtualFileDrop(zip_data.Get(), items);
    Check(read_ok && items.size() >= 4, L"ReadVirtualFileDrop reads real zipfldr multi-level descriptor tree");
    if (!read_ok) return;

    const fsys::path out_sync = root / L"zipfldr_extract_sync";
    std::vector<std::wstring> created_sync;
    std::wstring err;
    const bool sync_ok = ExtractVirtualFileDropSync(zip_data.Get(), items, out_sync.wstring(), &created_sync, &err);
    const DWORD hello_attrs = GetFileAttributesW((out_sync / L"hello.txt").c_str());
    Check(sync_ok &&
          ReadFileBytes(out_sync / L"hello.txt") == "Hello from real Win11 zipfldr!" &&
          ReadFileBytes(out_sync / L"nested" / L"sub" / L"deep.txt") == "Deep nested zipfldr content 12345" &&
          fsys::is_directory(out_sync / L"empty_folder") &&
          hello_attrs != INVALID_FILE_ATTRIBUTES && (hello_attrs & FILE_ATTRIBUTE_VIRTUAL) == 0,
          L"real zipfldr ExtractVirtualFileDropSync extracts multi-level tree and strips FILE_ATTRIBUTE_VIRTUAL");

    const fsys::path out_queue = root / L"zipfldr_extract_queue";
    HANDLE done_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> queue_ok{false};
    const bool queued = QueueVirtualFileDrop(
        out_queue.wstring(), zip_data.Get(), items,
        [&](bool ok, std::vector<std::wstring>) {
            queue_ok.store(ok);
            SetEvent(done_ev);
        });
    const bool waited = queued && WaitWithStaPump(done_ev, 15000);
    CloseHandle(done_ev);
    Check(queued && waited && queue_ok.load() &&
          ReadFileBytes(out_queue / L"hello.txt") == "Hello from real Win11 zipfldr!" &&
          ReadFileBytes(out_queue / L"nested" / L"sub" / L"deep.txt") == "Deep nested zipfldr content 12345" &&
          fsys::is_directory(out_queue / L"empty_folder"),
          L"real zipfldr QueueVirtualFileDrop completes end-to-end");
}

} // namespace

int wmain() {
    const HRESULT ole_hr = OleInitialize(nullptr);
    if (FAILED(ole_hr)) {
        wprintf(L"[FAIL] OleInitialize failed: 0x%08lX\n", static_cast<unsigned long>(ole_hr));
        return 1;
    }

    const fsys::path root = fsys::temp_directory_path() /
        (L"pulse-virtual-file-drop-test-" + std::to_wstring(GetCurrentProcessId()));
    ForceRemove(root);
    fsys::create_directories(root);

    TestVirtualRelativePaths();
    TestArchiverTempMatchers(root);
    TestMockVirtualDrops(root);
    TestRepositoryVirtualDrop(root);
    TestRealZipfldrComE2E(root);

    ForceRemove(root);
    OleUninitialize();
    wprintf(L"Virtual file drop: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
