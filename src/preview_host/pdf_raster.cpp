// pdf_raster.cpp — see pdf_raster.h.
#include "pdf_raster.h"
#include "request_cancel.h"
#include "../../third_party/pdfium/include/fpdfview.h"
#include "../../third_party/pdfium/include/fpdf_progressive.h"
#include "../../third_party/pdfium/include/fpdf_text.h"
#include "../../third_party/pdfium/include/fpdf_searchex.h"
#include "../common/pdf_find_geometry.h"
#include "../../third_party/pdfium/include/fpdf_doc.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <psapi.h>
#include <cstdio>
#include <utility>

namespace pulse::preview {
namespace {

struct PdfTrace {
    HANDLE file = INVALID_HANDLE_VALUE;
    LARGE_INTEGER start{}, frequency{};
    PdfTrace() {
        wchar_t path[32768]{};
        const DWORD length = GetEnvironmentVariableW(L"PULSE_TEST_PDF_TRACE", path, ARRAYSIZE(path));
        if (!length || length >= ARRAYSIZE(path)) return;
        file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        QueryPerformanceFrequency(&frequency); QueryPerformanceCounter(&start);
        Log("request_begin");
    }
    ~PdfTrace() {
        Log("request_released");
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
    void Log(const char* stage) const {
        if (file == INVALID_HANDLE_VALUE || !frequency.QuadPart) return;
        PROCESS_MEMORY_COUNTERS_EX memory{}; memory.cb = sizeof(memory);
        const BOOL sampled = GetProcessMemoryInfo(GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
        const double elapsed = double(now.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
        char line[224];
        const int count = std::snprintf(line, sizeof(line),
            "pid=%lu request=%lld elapsed_ms=%.3f stage=%s private=%llu working=%llu sampled=%d\r\n",
            GetCurrentProcessId(), start.QuadPart, elapsed, stage,
            static_cast<unsigned long long>(memory.PrivateUsage),
            static_cast<unsigned long long>(memory.WorkingSetSize), sampled != FALSE);
        if (count > 0 && count < static_cast<int>(sizeof(line))) {
            DWORD written = 0; WriteFile(file, line, static_cast<DWORD>(count), &written, nullptr);
            FlushFileBuffers(file);
        }
    }
};

// The preview host serves requests on one thread, so the library is set up
// once on first use and kept for the life of the process.
struct PdfApi {
    HMODULE module = nullptr;
#define PDF_FN(name) decltype(&name) name##_fn = nullptr
    PDF_FN(FPDF_InitLibraryWithConfig); PDF_FN(FPDF_LoadCustomDocument);
    PDF_FN(FPDF_LoadMemDocument);
    PDF_FN(FPDF_CloseDocument); PDF_FN(FPDF_GetLastError);
    PDF_FN(FPDF_GetPageCount); PDF_FN(FPDF_LoadPage); PDF_FN(FPDF_ClosePage);
    PDF_FN(FPDF_GetPageWidthF); PDF_FN(FPDF_GetPageHeightF);
    PDF_FN(FPDF_RenderPageBitmap); PDF_FN(FPDFBitmap_CreateEx);
    PDF_FN(FPDF_RenderPageBitmap_Start); PDF_FN(FPDF_RenderPage_Continue); PDF_FN(FPDF_RenderPage_Close);
    PDF_FN(FPDFBitmap_FillRect); PDF_FN(FPDFBitmap_GetBuffer);
    PDF_FN(FPDFBitmap_GetStride); PDF_FN(FPDFBitmap_Destroy);
    PDF_FN(FPDFText_LoadPage); PDF_FN(FPDFText_ClosePage);
    PDF_FN(FPDFText_CountChars); PDF_FN(FPDFText_GetText);
    PDF_FN(FPDFText_GetCharIndexFromTextIndex); PDF_FN(FPDFText_GetCharBox);
    PDF_FN(FPDFText_GetUnicode); PDF_FN(FPDF_PageToDevice);
    PDF_FN(FPDFBookmark_GetFirstChild); PDF_FN(FPDFBookmark_GetNextSibling);
    PDF_FN(FPDFBookmark_GetTitle); PDF_FN(FPDFBookmark_GetDest);
    PDF_FN(FPDFBookmark_GetAction); PDF_FN(FPDFAction_GetDest);
    PDF_FN(FPDFDest_GetDestPageIndex);
#undef PDF_FN
    bool ready = false;

    PdfApi() {
        wchar_t exe[32768]{};
        const DWORD n = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
        if (!n || n >= ARRAYSIZE(exe)) return;
        std::wstring dll(exe, n);
        const size_t slash = dll.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return;
        dll.resize(slash + 1);
        dll += L"pdfium.dll";
        module = LoadLibraryExW(dll.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return;
#define PDF_LOAD(name) name##_fn = reinterpret_cast<decltype(name##_fn)>(GetProcAddress(module, #name)); if (!name##_fn) return
        PDF_LOAD(FPDF_InitLibraryWithConfig); PDF_LOAD(FPDF_LoadCustomDocument);
        FPDF_LoadMemDocument_fn = reinterpret_cast<decltype(FPDF_LoadMemDocument_fn)>(
            GetProcAddress(module, "FPDF_LoadMemDocument"));
        PDF_LOAD(FPDF_CloseDocument); PDF_LOAD(FPDF_GetLastError);
        PDF_LOAD(FPDF_GetPageCount); PDF_LOAD(FPDF_LoadPage); PDF_LOAD(FPDF_ClosePage);
        PDF_LOAD(FPDF_GetPageWidthF); PDF_LOAD(FPDF_GetPageHeightF);
        PDF_LOAD(FPDF_RenderPageBitmap); PDF_LOAD(FPDFBitmap_CreateEx);
        PDF_LOAD(FPDF_RenderPageBitmap_Start); PDF_LOAD(FPDF_RenderPage_Continue);
        PDF_LOAD(FPDF_RenderPage_Close);
        PDF_LOAD(FPDFBitmap_FillRect); PDF_LOAD(FPDFBitmap_GetBuffer);
        PDF_LOAD(FPDFBitmap_GetStride); PDF_LOAD(FPDFBitmap_Destroy);
#undef PDF_LOAD
#define PDF_OPT(name) name##_fn = reinterpret_cast<decltype(name##_fn)>(GetProcAddress(module, #name))
        PDF_OPT(FPDFText_LoadPage); PDF_OPT(FPDFText_ClosePage);
        PDF_OPT(FPDFText_CountChars); PDF_OPT(FPDFText_GetText);
        PDF_OPT(FPDFText_GetCharIndexFromTextIndex); PDF_OPT(FPDFText_GetCharBox);
        PDF_OPT(FPDFText_GetUnicode); PDF_OPT(FPDF_PageToDevice);
        PDF_OPT(FPDFBookmark_GetFirstChild); PDF_OPT(FPDFBookmark_GetNextSibling);
        PDF_OPT(FPDFBookmark_GetTitle); PDF_OPT(FPDFBookmark_GetDest);
        PDF_OPT(FPDFBookmark_GetAction); PDF_OPT(FPDFAction_GetDest);
        PDF_OPT(FPDFDest_GetDestPageIndex);
#undef PDF_OPT
        FPDF_LIBRARY_CONFIG config{};
        config.version = 2;
        FPDF_InitLibraryWithConfig_fn(&config);
        ready = true;
    }
};

PdfApi& Api() {
    static PdfApi api;
    return api;
}

struct ThumbnailBudget {
    bool enabled = false, exceeded = false;
    ULONGLONG deadline = GetTickCount64() + 2000, next_memory_check = 0;
    bool Exceeded(bool sample_now = false) {
        if (IsCurrentRequestCancelled()) return exceeded = true;
        if (!enabled) return false;
        if (exceeded) return true;
        const auto now = GetTickCount64();
        if (now >= deadline) return exceeded = true;
        if (sample_now || now >= next_memory_check) {
            next_memory_check = now + 16;
            PROCESS_MEMORY_COUNTERS_EX memory{}; memory.cb = sizeof(memory);
            if (GetProcessMemoryInfo(GetCurrentProcess(),
                    reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)) &&
                memory.PrivateUsage >= 128ull * 1024 * 1024) return exceeded = true;
        }
        return false;
    }
    static FPDF_BOOL Pause(IFSDK_PAUSE* pause) {
        return static_cast<ThumbnailBudget*>(pause->user)->Exceeded() ? 1 : 0;
    }
};

// Buffered random-access reader: PDFium issues many small reads while it parses
// the cross-reference table and the first page's objects.
struct Reader {
    HANDLE file = INVALID_HANDLE_VALUE;
    unsigned long size = 0;
    std::array<unsigned char, 64 * 1024> cache{};
    unsigned long offset = 0;
    DWORD available = 0;
    ThumbnailBudget* budget = nullptr;

    static int Read(void* context, unsigned long position, unsigned char* data,
                    unsigned long count) {
        auto& self = *static_cast<Reader*>(context);
        if (self.file == INVALID_HANDLE_VALUE) return 0;
        if (IsCurrentRequestCancelled()) return 0;
        if (self.budget && self.budget->Exceeded()) return 0;
        if (position > self.size || count > self.size - position) return 0;
        while (count) {
            if (IsCurrentRequestCancelled()) return 0;
            if (self.budget && self.budget->Exceeded()) return 0;
            if (position < self.offset || position >= self.offset + self.available) {
                self.offset = position;
                self.available = 0;
                LARGE_INTEGER at{};
                at.QuadPart = position;
                if (!SetFilePointerEx(self.file, at, nullptr, FILE_BEGIN)) return 0;
                const DWORD want = static_cast<DWORD>((std::min)(
                    static_cast<unsigned long>(self.cache.size()), self.size - position));
                if (!ReadFile(self.file, self.cache.data(), want, &self.available, nullptr) ||
                    !self.available)
                    return 0;
            }
            const DWORD from = position - self.offset;
            const DWORD n = (std::min)(static_cast<DWORD>(count), self.available - from);
            memcpy(data, self.cache.data() + from, n);
            count -= n;
            position += n;
            data += n;
        }
        return 1;
    }
};

struct CachedPdfDoc {
    std::wstring path;
    uint64_t file_size = 0;
    uint32_t mtime_low = 0;
    uint32_t mtime_high = 0;
    uint64_t last_used = 0;
    std::vector<unsigned char> mem_bytes;
    std::unique_ptr<Reader> reader;
    FPDF_DOCUMENT doc = nullptr;
    int page_count = 0;
    PdfApi* api = nullptr;

    ~CachedPdfDoc() {
        if (doc && api && api->FPDF_CloseDocument_fn) {
            api->FPDF_CloseDocument_fn(doc);
            doc = nullptr;
        }
    }
};

struct PdfDocCache {
    static constexpr size_t kMaxDocs = 2;
    std::mutex mutex;
    std::vector<std::shared_ptr<CachedPdfDoc>> entries;
    uint64_t use_seq = 0;
    PdfCacheStats stats{};

    std::shared_ptr<CachedPdfDoc> Find(const std::wstring& path, uint64_t file_size,
                                       uint32_t mtime_low, uint32_t mtime_high,
                                       bool mem_only) {
        std::lock_guard lock(mutex);
        for (const auto& entry : entries) {
            if (entry->path == path && entry->file_size == file_size &&
                entry->mtime_low == mtime_low && entry->mtime_high == mtime_high) {
                if (mem_only && entry->mem_bytes.empty()) continue;
                entry->last_used = ++use_seq;
                ++stats.hits;
                return entry;
            }
        }
        return nullptr;
    }

    void Insert(std::shared_ptr<CachedPdfDoc> doc_entry) {
        std::lock_guard lock(mutex);
        for (auto& existing : entries) {
            if (existing->path == doc_entry->path) {
                doc_entry->last_used = ++use_seq;
                existing = std::move(doc_entry);
                ++stats.loads;
                return;
            }
        }
        if (entries.size() >= kMaxDocs) {
            auto victim = std::min_element(entries.begin(), entries.end(),
                [](const auto& a, const auto& b) { return a->last_used < b->last_used; });
            entries.erase(victim);
            ++stats.evictions;
        }
        doc_entry->last_used = ++use_seq;
        entries.push_back(std::move(doc_entry));
        ++stats.loads;
    }

    void RecordUncachedLoad() {
        std::lock_guard lock(mutex);
        ++stats.loads;
    }

    void Clear() {
        std::vector<std::shared_ptr<CachedPdfDoc>> dropped;
        {
            std::lock_guard lock(mutex);
            dropped.swap(entries);
        }
        dropped.clear();
    }

    PdfCacheStats Stats() {
        std::lock_guard lock(mutex);
        return stats;
    }

    void ResetStats() {
        std::lock_guard lock(mutex);
        stats = {};
    }
};

PdfDocCache& DocCache() {
    static PdfDocCache cache;
    return cache;
}

struct ScopedReaderFile {
    Reader* reader = nullptr;
    HANDLE owned_handle = INVALID_HANDLE_VALUE;
    ~ScopedReaderFile() {
        if (reader) reader->file = INVALID_HANDLE_VALUE;
        if (owned_handle != INVALID_HANDLE_VALUE) CloseHandle(owned_handle);
    }
};

bool QueryPdfStamp(const std::wstring& path, uint64_t& size_out,
                   uint32_t& mtime_low_out, uint32_t& mtime_high_out) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    size_out = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    mtime_low_out = data.ftLastWriteTime.dwLowDateTime;
    mtime_high_out = data.ftLastWriteTime.dwHighDateTime;
    return true;
}

bool HasPdfHeaderMarker(const unsigned char* head, DWORD got) noexcept {
    if (got < 5) return false;
    for (DWORD i = 0; i + 5 <= got; ++i) {
        if (memcmp(head + i, "%PDF-", 5) == 0) return true;
    }
    return false;
}

void SetError(std::wstring* error, const wchar_t* text) {
    if (error) *error = text;
}

// Preview budget: very large sets (plotted drawing sets, scanned books) still
// open quickly because PDFium reads lazily, but the 32-bit FPDF_FILEACCESS
// length caps what it can address.
constexpr ULONGLONG kMaxPdfBytes = 1024ull * 1024 * 1024;
constexpr ULONGLONG kMemDocMaxBytes = 32ull * 1024 * 1024;
constexpr UINT kMaxRenderEdge = 4096;

struct UncachedDocOwner {
    PdfApi* api = nullptr;
    FPDF_DOCUMENT d = nullptr;
    PdfTrace* trace = nullptr;
    ~UncachedDocOwner() {
        if (d && api && api->FPDF_CloseDocument_fn) api->FPDF_CloseDocument_fn(d);
        if (trace) trace->Log("document_released");
    }
};

struct LoadedPdfSession {
    std::shared_ptr<CachedPdfDoc> cached_doc;
    UncachedDocOwner uncached_doc_owner;
    std::unique_ptr<Reader> uncached_reader;
    ScopedReaderFile borrowed_file;
    FPDF_DOCUMENT doc = nullptr;
    int pages = 0;
};

template <typename CancelPred>
bool AcquirePdfSession(PdfApi& api, const std::wstring& path, bool thumbnail,
                       ThumbnailBudget& budget, PdfTrace& trace, CancelPred&& cancelled_or_budget,
                       LoadedPdfSession& sess, std::wstring* error) {
    sess.uncached_doc_owner = UncachedDocOwner{&api, nullptr, &trace};
    uint64_t stamp_size = 0;
    uint32_t stamp_low = 0, stamp_high = 0;
    const bool have_stamp = QueryPdfStamp(path, stamp_size, stamp_low, stamp_high);
    if (have_stamp) {
        sess.cached_doc = DocCache().Find(path, stamp_size, stamp_low, stamp_high, thumbnail);
    }
    if (sess.cached_doc) {
        sess.doc = sess.cached_doc->doc;
        sess.pages = sess.cached_doc->page_count;
        if (!sess.cached_doc->reader && sess.cached_doc->mem_bytes.empty()) {
            sess.doc = nullptr;
        } else if (sess.cached_doc->reader) {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
            if (f == INVALID_HANDLE_VALUE) {
                sess.cached_doc.reset();
                sess.doc = nullptr;
            } else {
                sess.borrowed_file.owned_handle = f;
                sess.borrowed_file.reader = sess.cached_doc->reader.get();
                sess.borrowed_file.reader->file = f;
                sess.borrowed_file.reader->offset = 0;
                sess.borrowed_file.reader->available = 0;
            }
        }
    }
    if (sess.doc) return true;

    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (file == INVALID_HANDLE_VALUE) { SetError(error, L"pdf-open-failed"); return false; }
    LARGE_INTEGER bytes{};
    if (!GetFileSizeEx(file, &bytes) || bytes.QuadPart < 8) {
        CloseHandle(file); SetError(error, L"pdf-open-failed"); return false;
    }
    if (static_cast<ULONGLONG>(bytes.QuadPart) > kMaxPdfBytes) {
        CloseHandle(file); SetError(error, L"pdf-too-large"); return false;
    }
    unsigned char head[1024]{};
    DWORD got = 0;
    if (!ReadFile(file, head, sizeof(head), &got, nullptr) || got < 5) {
        CloseHandle(file); SetError(error, L"pdf-open-failed"); return false;
    }
    if (!HasPdfHeaderMarker(head, got)) {
        CloseHandle(file); SetError(error, L"pdf-not-pdf"); return false;
    }
    FILETIME ft_write{};
    if (GetFileTime(file, nullptr, nullptr, &ft_write)) {
        stamp_size = static_cast<uint64_t>(bytes.QuadPart);
        stamp_low = ft_write.dwLowDateTime;
        stamp_high = ft_write.dwHighDateTime;
    }

    if (!thumbnail && static_cast<ULONGLONG>(bytes.QuadPart) <= kMemDocMaxBytes && api.FPDF_LoadMemDocument_fn) {
        auto entry = std::make_shared<CachedPdfDoc>();
        entry->api = &api;
        entry->path = path;
        entry->file_size = static_cast<uint64_t>(bytes.QuadPart);
        entry->mtime_low = stamp_low;
        entry->mtime_high = stamp_high;
        entry->mem_bytes.resize(static_cast<size_t>(bytes.QuadPart));
        LARGE_INTEGER zero{};
        SetFilePointerEx(file, zero, nullptr, FILE_BEGIN);
        size_t total_read = 0;
        bool read_ok = true;
        while (total_read < entry->mem_bytes.size()) {
            const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(
                1024u * 1024u, entry->mem_bytes.size() - total_read));
            DWORD n = 0;
            if (!ReadFile(file, entry->mem_bytes.data() + total_read, chunk, &n, nullptr) || !n) {
                read_ok = false; break;
            }
            total_read += n;
        }
        CloseHandle(file);
        if (!read_ok) { SetError(error, L"pdf-open-failed"); return false; }
        trace.Log("document_load_begin");
        entry->doc = api.FPDF_LoadMemDocument_fn(entry->mem_bytes.data(),
            static_cast<int>(entry->mem_bytes.size()), nullptr);
        trace.Log("document_load_end");
        if (cancelled_or_budget()) return false;
        if (!entry->doc) {
            SetError(error, api.FPDF_GetLastError_fn() == FPDF_ERR_PASSWORD ? L"pdf-password" : L"pdf-load-failed");
            return false;
        }
        trace.Log("page_count_begin");
        sess.pages = api.FPDF_GetPageCount_fn(entry->doc);
        trace.Log("page_count_end");
        if (cancelled_or_budget()) return false;
        if (sess.pages <= 0) { SetError(error, L"pdf-empty"); return false; }
        entry->page_count = sess.pages;
        sess.doc = entry->doc;
        sess.cached_doc = entry;
        DocCache().Insert(std::move(entry));
        return true;
    }

    if (!thumbnail) {
        auto entry = std::make_shared<CachedPdfDoc>();
        entry->api = &api;
        entry->path = path;
        entry->file_size = static_cast<uint64_t>(bytes.QuadPart);
        entry->mtime_low = stamp_low;
        entry->mtime_high = stamp_high;
        entry->reader = std::make_unique<Reader>();
        entry->reader->size = static_cast<unsigned long>(bytes.QuadPart);
        sess.borrowed_file.owned_handle = file;
        sess.borrowed_file.reader = entry->reader.get();
        sess.borrowed_file.reader->file = file;
        FPDF_FILEACCESS access{entry->reader->size, Reader::Read, entry->reader.get()};
        trace.Log("document_load_begin");
        entry->doc = api.FPDF_LoadCustomDocument_fn(&access, nullptr);
        trace.Log("document_load_end");
        if (cancelled_or_budget()) return false;
        if (!entry->doc) {
            SetError(error, api.FPDF_GetLastError_fn() == FPDF_ERR_PASSWORD ? L"pdf-password" : L"pdf-load-failed");
            return false;
        }
        trace.Log("page_count_begin");
        sess.pages = api.FPDF_GetPageCount_fn(entry->doc);
        trace.Log("page_count_end");
        if (cancelled_or_budget()) return false;
        if (sess.pages <= 0) { SetError(error, L"pdf-empty"); return false; }
        entry->page_count = sess.pages;
        sess.doc = entry->doc;
        sess.cached_doc = entry;
        DocCache().Insert(std::move(entry));
        return true;
    }

    sess.uncached_reader = std::make_unique<Reader>();
    sess.uncached_reader->size = static_cast<unsigned long>(bytes.QuadPart);
    sess.uncached_reader->budget = &budget;
    sess.borrowed_file.owned_handle = file;
    sess.borrowed_file.reader = sess.uncached_reader.get();
    sess.borrowed_file.reader->file = file;
    FPDF_FILEACCESS access{sess.uncached_reader->size, Reader::Read, sess.uncached_reader.get()};
    trace.Log("document_load_begin");
    sess.uncached_doc_owner.d = api.FPDF_LoadCustomDocument_fn(&access, nullptr);
    trace.Log("document_load_end");
    if (cancelled_or_budget()) return false;
    if (!sess.uncached_doc_owner.d) {
        SetError(error, api.FPDF_GetLastError_fn() == FPDF_ERR_PASSWORD ? L"pdf-password" : L"pdf-load-failed");
        return false;
    }
    trace.Log("page_count_begin");
    sess.pages = api.FPDF_GetPageCount_fn(sess.uncached_doc_owner.d);
    trace.Log("page_count_end");
    if (cancelled_or_budget()) return false;
    if (sess.pages <= 0) { SetError(error, L"pdf-empty"); return false; }
    sess.doc = sess.uncached_doc_owner.d;
    DocCache().RecordUncachedLoad();
    return true;
}

// Geometry offsets and the searchable field use exactly the same normalization.
template<class Sink>
void ForEachPdfSearchChar(std::wstring_view src, Sink sink) {
    bool prev_space = false;
    for (size_t i = 0; i < src.size(); ++i) {
        const auto c = src[i];
        if (c == L'\t' || c == L'\r' || c == L'\n') {
            if (!prev_space) sink(L' ', i);
            prev_space = true;
        } else {
            sink(c, i);
            prev_space = c == L' ';
        }
    }
}
void AppendSanitizedField(std::wstring& dst, const std::wstring& src) {
    ForEachPdfSearchChar(src, [&](wchar_t c, size_t) {
        if (c == L'\\') dst.push_back(c);
        dst.push_back(c);
    });
}

void AppendBookmarkTree(PdfApi& api, FPDF_DOCUMENT doc, FPDF_BOOKMARK parent, uint32_t depth,
                        int page_count, uint32_t& emitted, std::wstring& out) {
    if (depth > 8 || emitted >= 512 || !api.FPDFBookmark_GetFirstChild_fn ||
        !api.FPDFBookmark_GetNextSibling_fn || !api.FPDFBookmark_GetTitle_fn) {
        return;
    }
    for (FPDF_BOOKMARK bm = api.FPDFBookmark_GetFirstChild_fn(doc, parent);
         bm && emitted < 512;
         bm = api.FPDFBookmark_GetNextSibling_fn(doc, bm)) {
        const unsigned long bytes = api.FPDFBookmark_GetTitle_fn(bm, nullptr, 0);
        std::wstring title;
        if (bytes >= 2 && bytes <= 4096) {
            title.resize(bytes / 2);
            api.FPDFBookmark_GetTitle_fn(bm, title.data(), bytes);
            while (!title.empty() && title.back() == L'\0') title.pop_back();
        }
        int dest_page = 0;
        if (api.FPDFDest_GetDestPageIndex_fn) {
            FPDF_DEST dest = api.FPDFBookmark_GetDest_fn ? api.FPDFBookmark_GetDest_fn(doc, bm) : nullptr;
            if (!dest && api.FPDFBookmark_GetAction_fn && api.FPDFAction_GetDest_fn) {
                if (FPDF_ACTION act = api.FPDFBookmark_GetAction_fn(bm)) {
                    dest = api.FPDFAction_GetDest_fn(doc, act);
                }
            }
            if (dest) {
                const int idx = api.FPDFDest_GetDestPageIndex_fn(doc, dest);
                if (idx >= 0 && idx < page_count) dest_page = idx;
            }
        }
        if (!title.empty()) {
            out += L"O\t" + std::to_wstring(depth) + L"\t" + std::to_wstring(dest_page) + L"\t";
            AppendSanitizedField(out, title);
            out.push_back(L'\n');
            ++emitted;
        }
        AppendBookmarkTree(api, doc, bm, depth + 1, page_count, emitted, out);
    }
}

std::wstring ReadSinglePageText(PdfApi& api, FPDF_DOCUMENT doc, int page_index, bool* partial = nullptr,
                                std::wstring* geometry = nullptr) {
    const auto missing = [&] { if (partial) *partial = true; return std::wstring{}; };
    if (!api.FPDFText_LoadPage_fn || !api.FPDFText_ClosePage_fn ||
        !api.FPDFText_CountChars_fn || !api.FPDFText_GetText_fn) {
        return missing();
    }
    FPDF_PAGE page = api.FPDF_LoadPage_fn(doc, page_index);
    if (!page) return missing();
    struct PageGuard { PdfApi& api; FPDF_PAGE p; ~PageGuard() { api.FPDF_ClosePage_fn(p); } } pg{api, page};
    FPDF_TEXTPAGE tp = api.FPDFText_LoadPage_fn(page);
    if (!tp) return missing();
    struct TpGuard { PdfApi& api; FPDF_TEXTPAGE t; ~TpGuard() { api.FPDFText_ClosePage_fn(t); } } tg{api, tp};
    const int count = api.FPDFText_CountChars_fn(tp);
    if (count < 0) return missing();
    if (count == 0) return {};
    const int capped = (std::min)(count, 256 * 1024);
    if (partial && capped != count) *partial = true;
    std::wstring buf(static_cast<size_t>(capped) + 2u, L'\0');
    const int written = api.FPDFText_GetText_fn(tp, 0, capped, reinterpret_cast<unsigned short*>(buf.data()));
    if (written <= 0) return missing();
    size_t len = (std::min<size_t>)(static_cast<size_t>(written), buf.size());
    while (len > 0 && buf[len - 1] == L'\0') --len;
    buf.resize(len);
    if (geometry && api.FPDFText_GetCharIndexFromTextIndex_fn && api.FPDFText_GetCharBox_fn &&
        api.FPDFText_GetUnicode_fn && api.FPDF_PageToDevice_fn) {
        uint32_t offset = 0;
        ForEachPdfSearchChar(buf, [&](wchar_t c, size_t raw_offset) {
            const uint32_t normalized_offset = offset++;
            if (normalized_offset >= kPdfGeometryMaxChars || c <= L' ' || IsCurrentRequestCancelled()) return;
            const int index = api.FPDFText_GetCharIndexFromTextIndex_fn(tp, static_cast<int>(raw_offset));
            // If PDFium can't map the text unit (e.g. synthesized text or a
            // ligature), let that result fall back rather than guessing a box.
            if (index < 0 || api.FPDFText_GetUnicode_fn(tp, index) != static_cast<unsigned long>(c)) return;
            double left, right, bottom, top;
            if (!api.FPDFText_GetCharBox_fn(tp, index, &left, &right, &bottom, &top) ||
                !std::isfinite(left) || !std::isfinite(right) || !std::isfinite(bottom) || !std::isfinite(top) ||
                (std::max)({std::abs(left), std::abs(right), std::abs(bottom), std::abs(top)}) > 10000000.0)
                return;
            int x0 = kPdfGeometryUnits, y0 = kPdfGeometryUnits, x1 = 0, y1 = 0;
            for (const double px : {left, right}) for (const double py : {bottom, top}) {
                int x = 0, y = 0;
                if (!api.FPDF_PageToDevice_fn(page, 0, 0, kPdfGeometryUnits, kPdfGeometryUnits, 0, px, py, &x, &y))
                    return;
                x0 = (std::min)(x0, x); y0 = (std::min)(y0, y);
                x1 = (std::max)(x1, x); y1 = (std::max)(y1, y);
            }
            x0 = std::clamp(x0, 0, kPdfGeometryUnits); y0 = std::clamp(y0, 0, kPdfGeometryUnits);
            x1 = std::clamp(x1, 0, kPdfGeometryUnits); y1 = std::clamp(y1, 0, kPdfGeometryUnits);
            if (x1 <= x0 || y1 <= y0) return;
            wchar_t line[96]{};
            swprintf_s(line, L"%u\t%d\t%d\t%d\t%d\n", normalized_offset, x0, y0, x1, y1);
            geometry->append(line);
        });
    }
    return buf;
}

} // namespace

bool RasterizePdfFile(const std::wstring& path, UINT max_edge,
                      std::vector<unsigned char>& pixels,
                      UINT& width, UINT& height, UINT& stride,
                      UINT& source_width, UINT& source_height,
                      std::wstring* error, UINT page_index, UINT* page_count, bool thumbnail) {
    ThumbnailBudget budget; budget.enabled = thumbnail;
    PdfTrace trace;
    if (page_count) *page_count = 0;
    pixels.clear();
    width = height = stride = source_width = source_height = 0;
    const auto cancelled_or_budget = [&]() {
        if (IsCurrentRequestCancelled()) {
            trace.Log("cancelled");
            pixels.clear(); width = height = stride = source_width = source_height = 0;
            if (page_count) *page_count = 0;
            SetError(error, L"cancelled");
            return true;
        }
        if (!budget.Exceeded(true)) return false;
        trace.Log("budget_exceeded");
        pixels.clear(); width = height = stride = source_width = source_height = 0;
        if (page_count) *page_count = 0;
        SetError(error, L"pdf-thumbnail-budget");
        return true;
    };
    trace.Log("library_begin");
    PdfApi& api = Api();
    trace.Log("library_end");
    if (cancelled_or_budget()) return false;
    if (!api.ready) {
        SetError(error, L"pdfium-unavailable");
        return false;
    }

    LoadedPdfSession sess;
    if (!AcquirePdfSession(api, path, thumbnail, budget, trace, cancelled_or_budget, sess, error)) {
        return false;
    }
    FPDF_DOCUMENT doc = sess.doc;
    const int pages = sess.pages;

    const int index = static_cast<int>((std::min)(page_index, static_cast<UINT>(pages - 1)));
    trace.Log("page_load_begin");
    FPDF_PAGE page = api.FPDF_LoadPage_fn(doc, index);
    trace.Log("page_load_end");
    struct PageOwner {
        PdfApi& api; FPDF_PAGE p; PdfTrace& trace;
        ~PageOwner() { if (p) api.FPDF_ClosePage_fn(p); trace.Log("page_released"); }
    } page_owner{api, page, trace};
    if (cancelled_or_budget()) return false;
    if (!page) {
        SetError(error, L"pdf-page-failed");
        return false;
    }

    // Page size in points (1/72 in), already accounting for /Rotate.
    const float page_w = api.FPDF_GetPageWidthF_fn(page);
    const float page_h = api.FPDF_GetPageHeightF_fn(page);
    if (!(page_w > 0.5f) || !(page_h > 0.5f) || !std::isfinite(page_w) || !std::isfinite(page_h)) {
        SetError(error, L"pdf-page-failed");
        return false;
    }
    source_width = static_cast<UINT>(std::lround(page_w * 96.0f / 72.0f));
    source_height = static_cast<UINT>(std::lround(page_h * 96.0f / 72.0f));

    const UINT edge = (std::clamp)(max_edge ? max_edge : 256u, 16u, kMaxRenderEdge);
    const float scale = static_cast<float>(edge) / (std::max)(page_w, page_h);
    const int bw = (std::max)(1, static_cast<int>(std::lround(page_w * scale)));
    const int bh = (std::max)(1, static_cast<int>(std::lround(page_h * scale)));

    trace.Log("bitmap_create_begin");
    FPDF_BITMAP bitmap = api.FPDFBitmap_CreateEx_fn(bw, bh, FPDFBitmap_BGRA, nullptr, 0);
    trace.Log("bitmap_create_end");
    if (!bitmap) {
        SetError(error, L"pdf-render-failed");
        return false;
    }
    struct BitmapOwner {
        PdfApi& api; FPDF_BITMAP b; PdfTrace& trace;
        ~BitmapOwner() { api.FPDFBitmap_Destroy_fn(b); trace.Log("bitmap_released"); }
    } bitmap_owner{api, bitmap, trace};
    if (cancelled_or_budget()) return false;
    // Paper is white regardless of theme; PDF content assumes it. Every pixel
    // stays opaque, so straight BGRA equals the premultiplied form WIC returns.
    api.FPDFBitmap_FillRect_fn(bitmap, 0, 0, bw, bh, 0xFFFFFFFF);
    trace.Log("render_begin");
    {
        IFSDK_PAUSE pause{1, ThumbnailBudget::Pause, &budget};
        struct RenderOwner {
            PdfApi& api; FPDF_PAGE page; PdfTrace& trace;
            ~RenderOwner() { api.FPDF_RenderPage_Close_fn(page); trace.Log("render_released"); }
        } render_owner{api, page, trace};
        const int render_flags = thumbnail ? (FPDF_ANNOT | FPDF_RENDER_LIMITEDIMAGECACHE) : FPDF_ANNOT;
        int status = api.FPDF_RenderPageBitmap_Start_fn(bitmap, page, 0, 0, bw, bh, 0, render_flags, &pause);
        while (status == FPDF_RENDER_TOBECONTINUED) {
            if (cancelled_or_budget()) return false;
            status = api.FPDF_RenderPage_Continue_fn(page, &pause);
        }
        if (cancelled_or_budget()) return false;
        if (status != FPDF_RENDER_DONE) {
            SetError(error, L"pdf-render-failed");
            return false;
        }
    }
    trace.Log("render_end");

    const auto* buffer = static_cast<const unsigned char*>(api.FPDFBitmap_GetBuffer_fn(bitmap));
    const int src_stride = api.FPDFBitmap_GetStride_fn(bitmap);
    if (!buffer || src_stride < bw * 4) {
        SetError(error, L"pdf-render-failed");
        return false;
    }
    width = static_cast<UINT>(bw);
    height = static_cast<UINT>(bh);
    stride = width * 4;
    pixels.resize(static_cast<size_t>(stride) * height);
    if (src_stride == static_cast<int>(stride)) {
        const uint32_t* s32 = reinterpret_cast<const uint32_t*>(buffer);
        uint32_t* d32 = reinterpret_cast<uint32_t*>(pixels.data());
        const size_t n = static_cast<size_t>(width) * height;
        for (size_t i = 0; i < n; ++i) d32[i] = s32[i] | 0xFF000000u;
    } else {
        for (UINT y = 0; y < height; ++y) {
            const uint32_t* s32 = reinterpret_cast<const uint32_t*>(buffer + static_cast<size_t>(src_stride) * y);
            uint32_t* d32 = reinterpret_cast<uint32_t*>(pixels.data() + static_cast<size_t>(stride) * y);
            for (UINT x = 0; x < width; ++x) d32[x] = s32[x] | 0xFF000000u;
        }
    }
    if (cancelled_or_budget()) return false;
    if (page_count) *page_count = static_cast<UINT>(pages);
    return true;
}

bool ExtractPdfTextPayload(const std::wstring& path, uint32_t token, std::wstring& out) {
    out.clear();
    PdfApi& api = Api();
    if (!api.ready) return false;
    ThumbnailBudget budget;
    PdfTrace trace;
    auto cancelled = []() { return IsCurrentRequestCancelled(); };
    LoadedPdfSession sess;
    std::wstring err;
    if (!AcquirePdfSession(api, path, false, budget, trace, cancelled, sess, &err) || !sess.doc || sess.pages <= 0) {
        return false;
    }
    if ((token & ~kPdfGeometryPageMask) == kPdfGeometryToken) {
        const uint32_t page = token & kPdfGeometryPageMask;
        if (page >= static_cast<uint32_t>(sess.pages)) return false;
        out = L"PULSEPDFG\t1\n";
        ReadSinglePageText(api, sess.doc, static_cast<int>(page), nullptr, &out);
        if (cancelled()) { out.clear(); return false; }
        return true;
    }
    const bool initial = token == kPdfTextIndexToken;
    const bool continuation = (token & ~kPdfGeometryPageMask) == kPdfTextContinueToken;
    if (!initial && !continuation) {
        const int idx = static_cast<int>((std::min)(token, static_cast<uint32_t>(sess.pages - 1)));
        out = ReadSinglePageText(api, sess.doc, idx);
        return true;
    }

    const int start = initial ? 0 : static_cast<int>(token & kPdfGeometryPageMask);
    if (start >= sess.pages) return false;
    out = L"PULSEPDFT\t1\n";
    if (initial) {
        uint32_t emitted_bookmarks = 0;
        AppendBookmarkTree(api, sess.doc, nullptr, 0, sess.pages, emitted_bookmarks, out);
    }
    const int limit_pages = (std::min)(sess.pages, start + (initial ? 200 : static_cast<int>(kPdfTextContinuePages)));
    const size_t limit_chars = (initial ? 1536u : 128u) * 1024u;
    int p = start;
    bool partial = false;
    for (; p < limit_pages && (p == start || out.size() < limit_chars); ++p) {
        if (IsCurrentRequestCancelled()) {
            out.clear();
            return false;
        }
        bool page_incomplete = false;
        const auto page_text = ReadSinglePageText(api, sess.doc, p, &page_incomplete);
        if (!page_text.empty()) {
            std::wstring row = L"P\t" + std::to_wstring(p) + L"\t";
            AppendSanitizedField(row, page_text);
            row.push_back(L'\n');
            if (p != start && out.size() + row.size() > limit_chars) break;
            out += row;
        }
        partial |= page_incomplete;
    }
    if (cancelled()) { out.clear(); return false; }
    // N is the first page not scanned, even when the text budget ends a batch early.
    out += L"N\t" + std::to_wstring(p) + L"\n";
    if (partial) out += L"U\t1\n";
    if (partial || p < sess.pages) out += L"L\t1\n";
    return true;
}

void ClearPdfDocumentCache() noexcept {
    DocCache().Clear();
}

PdfCacheStats GetPdfCacheStats() noexcept {
    return DocCache().Stats();
}

void ResetPdfCacheStats() noexcept {
    DocCache().ResetStats();
}

} // namespace pulse::preview
