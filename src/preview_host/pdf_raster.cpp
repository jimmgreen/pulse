// pdf_raster.cpp — see pdf_raster.h.
#include "pdf_raster.h"
#include "preview_file_stamp.h"
#include "pdf_page_writer.h"
#include "request_cancel.h"
#include "../../third_party/pdfium/include/fpdfview.h"
#include "../../third_party/pdfium/include/fpdf_annot.h"
#include "../../third_party/pdfium/include/fpdf_edit.h"
#include "../../third_party/pdfium/include/fpdf_formfill.h"
#include "../../third_party/pdfium/include/fpdf_progressive.h"
#include "../../third_party/pdfium/include/fpdf_text.h"
#include "../../third_party/pdfium/include/fpdf_searchex.h"
#include "../common/pdf_find_geometry.h"
#include "../common/pdf_tile.h"
#include "../../third_party/pdfium/include/fpdf_doc.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <psapi.h>
#include <cstdio>
#include <utility>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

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
    PDF_FN(FPDFBitmap_Destroy);
    PDF_FN(FPDFText_LoadPage); PDF_FN(FPDFText_ClosePage);
    PDF_FN(FPDFText_CountChars); PDF_FN(FPDFText_GetText);
    PDF_FN(FPDFText_GetCharIndexFromTextIndex); PDF_FN(FPDFText_GetCharBox);
    PDF_FN(FPDFText_GetUnicode); PDF_FN(FPDF_PageToDevice);
    PDF_FN(FPDFBookmark_GetFirstChild); PDF_FN(FPDFBookmark_GetNextSibling);
    PDF_FN(FPDFBookmark_GetTitle); PDF_FN(FPDFBookmark_GetDest);
    PDF_FN(FPDFBookmark_GetAction); PDF_FN(FPDFAction_GetDest);
    PDF_FN(FPDFDest_GetDestPageIndex);
    PDF_FN(FPDFPage_CountObjects);
    PDF_FN(FPDFPage_GetAnnotCount); PDF_FN(FPDFPage_GetAnnot);
    PDF_FN(FPDFAnnot_GetSubtype); PDF_FN(FPDFPage_CloseAnnot);
    PDF_FN(FPDFDOC_InitFormFillEnvironment); PDF_FN(FPDFDOC_ExitFormFillEnvironment);
    PDF_FN(FORM_OnAfterLoadPage); PDF_FN(FORM_OnBeforeClosePage); PDF_FN(FPDF_FFLDraw);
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
        PDF_LOAD(FPDFBitmap_Destroy);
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
        PDF_OPT(FPDFPage_CountObjects);
        PDF_OPT(FPDFPage_GetAnnotCount); PDF_OPT(FPDFPage_GetAnnot);
        PDF_OPT(FPDFAnnot_GetSubtype); PDF_OPT(FPDFPage_CloseAnnot);
        PDF_OPT(FPDFDOC_InitFormFillEnvironment); PDF_OPT(FPDFDOC_ExitFormFillEnvironment);
        PDF_OPT(FORM_OnAfterLoadPage); PDF_OPT(FORM_OnBeforeClosePage); PDF_OPT(FPDF_FFLDraw);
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

// FPDF_ANNOT includes stamps but excludes all widgets, including the normal
// appearance of a signature field. Only create a read-only form environment
// for a page that needs one. Some writers omit the catalog's AcroForm entry.
bool HasPageWidgets(const PdfApi& api, FPDF_PAGE page) {
    if (!api.FPDFDOC_InitFormFillEnvironment_fn || !api.FPDFDOC_ExitFormFillEnvironment_fn ||
        !api.FORM_OnAfterLoadPage_fn || !api.FORM_OnBeforeClosePage_fn || !api.FPDF_FFLDraw_fn)
        return false;
    if (!api.FPDFPage_GetAnnotCount_fn || !api.FPDFPage_GetAnnot_fn ||
        !api.FPDFAnnot_GetSubtype_fn || !api.FPDFPage_CloseAnnot_fn) return true;
    const int count = api.FPDFPage_GetAnnotCount_fn(page);
    for (int i = 0; i < count; ++i) {
        if (IsCurrentRequestCancelled()) return false;
        // On heavily annotated pages let the renderer traverse the full list once.
        if (i >= 64) return true;
        const auto annot = api.FPDFPage_GetAnnot_fn(page, i);
        if (!annot) continue;
        const bool widget = api.FPDFAnnot_GetSubtype_fn(annot) == FPDF_ANNOT_WIDGET;
        api.FPDFPage_CloseAnnot_fn(annot);
        if (widget) return true;
    }
    return false;
}

struct PdfWidgetLayer final : FPDF_FORMFILLINFO {
    const PdfApi& api;
    FPDF_PAGE page;
    int index;
    FPDF_FORMHANDLE handle = nullptr;

    PdfWidgetLayer(const PdfApi& funcs, FPDF_DOCUMENT doc, FPDF_PAGE current, int number)
        : FPDF_FORMFILLINFO{}, api(funcs), page(current), index(number) {
        // No JavaScript platform, document actions, timers, focus or navigation.
        version = 2;
        xfa_disabled = 1;
        FFI_Invalidate = [](FPDF_FORMFILLINFO*, FPDF_PAGE, double, double, double, double) {};
        FFI_SetCursor = [](FPDF_FORMFILLINFO*, int) {};
        FFI_SetTimer = [](FPDF_FORMFILLINFO*, int, TimerCallback) { return 0; };
        FFI_KillTimer = [](FPDF_FORMFILLINFO*, int) {};
        FFI_GetLocalTime = [](FPDF_FORMFILLINFO*) { return FPDF_SYSTEMTIME{}; };
        FFI_GetPage = [](FPDF_FORMFILLINFO* info, FPDF_DOCUMENT, int requested) {
            auto& self = *static_cast<PdfWidgetLayer*>(info);
            return self.index == requested ? self.page : nullptr;
        };
        FFI_GetCurrentPage = [](FPDF_FORMFILLINFO* info, FPDF_DOCUMENT) {
            return static_cast<PdfWidgetLayer*>(info)->page;
        };
        FFI_GetRotation = [](FPDF_FORMFILLINFO*, FPDF_PAGE) { return 0; };
        FFI_ExecuteNamedAction = [](FPDF_FORMFILLINFO*, FPDF_BYTESTRING) {};
        handle = api.FPDFDOC_InitFormFillEnvironment_fn(doc, this);
        if (handle) api.FORM_OnAfterLoadPage_fn(page, handle);
    }
    PdfWidgetLayer(const PdfWidgetLayer&) = delete;
    PdfWidgetLayer& operator=(const PdfWidgetLayer&) = delete;
    ~PdfWidgetLayer() {
        if (!handle) return;
        api.FORM_OnBeforeClosePage_fn(page, handle);
        api.FPDFDOC_ExitFormFillEnvironment_fn(handle);
    }
};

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
    bool failed = false;

    static int Read(void* context, unsigned long position, unsigned char* data,
                    unsigned long count) {
        auto& self = *static_cast<Reader*>(context);
        // A partial read can leave PDFium with incomplete objects. Reopen the
        // document on the next request, including after cooperative cancellation.
        const bool previous_failure = self.failed;
        self.failed = true;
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
        self.failed = previous_failure;
        return 1;
    }
};

struct CachedPdfPage : pdf_store::Image {
    UINT index;
    UINT edge;
};

void MakeOpaque(std::vector<unsigned char>& pixels) {
    size_t i = 0;
#if defined(_M_X64) || defined(__x86_64__)
    // Most paper is already opaque. Test the alpha byte of every pixel
    // together and avoid dirtying cache lines that need no changes.
    const auto alpha = _mm_set1_epi32(static_cast<int>(0xff000000u));
    const auto full = _mm_set1_epi8(-1);
    for (; i + 64 <= pixels.size(); i += 64) {
        auto* p = reinterpret_cast<__m128i*>(pixels.data() + i);
        const auto a = _mm_loadu_si128(p), b = _mm_loadu_si128(p + 1);
        const auto c = _mm_loadu_si128(p + 2), d = _mm_loadu_si128(p + 3);
        const auto bits = _mm_and_si128(_mm_and_si128(a, b), _mm_and_si128(c, d));
        if ((_mm_movemask_epi8(_mm_cmpeq_epi8(bits, full)) & 0x8888) == 0x8888) continue;
        _mm_storeu_si128(p, _mm_or_si128(a, alpha));
        _mm_storeu_si128(p + 1, _mm_or_si128(b, alpha));
        _mm_storeu_si128(p + 2, _mm_or_si128(c, alpha));
        _mm_storeu_si128(p + 3, _mm_or_si128(d, alpha));
    }
#endif
    for (; i + 8 <= pixels.size(); i += 8) {
        uint64_t pair;
        std::memcpy(&pair, pixels.data() + i, sizeof(pair));
        pair |= 0xff000000ff000000ull;
        std::memcpy(pixels.data() + i, &pair, sizeof(pair));
    }
    if (i + 4 <= pixels.size()) pixels[i + 3] = 0xff;
}

struct CachedPdfDoc {
    std::wstring path;
    PreviewFileStamp stamp;
    uint64_t change_time = 0;
    bool local = false;
    uint64_t last_used = 0;
    std::vector<unsigned char> mem_bytes;
    std::unique_ptr<Reader> reader;
    FPDF_DOCUMENT doc = nullptr;
    int page_count = 0;
    PdfApi* api = nullptr;
    // A zoomed viewport can span twelve tiles plus two whole-page sizes.
    // Replaying the full page must not evict the first tile in every sweep.
    std::vector<std::shared_ptr<const CachedPdfPage>> rasters, tiles;
    std::array<std::pair<UINT, UINT>, 64> seen{};
    size_t next_seen = 0;

    // Only memory-backed documents can retain a parsed page. A custom
    // reader is detached from its file between host requests.
    FPDF_PAGE parsed = nullptr;
    int parsed_index = -1;

    void DropParsed() {
        if (parsed) api->FPDF_ClosePage_fn(std::exchange(parsed, nullptr));
        parsed_index = -1;
    }

    ~CachedPdfDoc() {
        DropParsed();
        if (doc && api && api->FPDF_CloseDocument_fn) {
            api->FPDF_CloseDocument_fn(doc);
            doc = nullptr;
        }
    }
};

struct PdfDocCache {
    static constexpr size_t kMaxDocs = 2;
    static constexpr size_t kPageBytesPerDoc = 96u << 20;
    static constexpr size_t kTileBytesPerDoc = 128u << 20;
    static constexpr size_t kParsedPrivateLimit = 256u << 20;
    std::mutex mutex;
    std::vector<std::shared_ptr<CachedPdfDoc>> entries;
    uint64_t use_seq = 0;
    PdfCacheStats stats{};
    pdf_store::Writer writer;

    // Each lookup follows a fresh file identity check. Only the exact
    // render size can satisfy a raster request.
    std::shared_ptr<const CachedPdfPage> Page(CachedPdfDoc& doc, UINT index, UINT edge, bool tiled) {
        std::lock_guard lock(mutex);
        auto& pages = tiled ? doc.tiles : doc.rasters;
        for (auto it = pages.begin(); it != pages.end(); ++it) {
            if ((*it)->index != index || (*it)->edge != edge) continue;
            std::rotate(pages.begin(), it, it + 1);
            ++stats.page_hits;
            return pages.front();
        }
        return {};
    }

    void Remember(CachedPdfDoc& doc, UINT index, UINT edge, UINT width, UINT height,
                  UINT source_width, UINT source_height, const std::vector<unsigned char>& pixels,
                  bool costly, const pdf_store::Key* save = nullptr, bool tiled = false) {
        const size_t budget = tiled ? kTileBytesPerDoc : kPageBytesPerDoc;
        if (!doc.stamp.valid || pixels.size() > budget ||
            (doc.reader && doc.reader->failed) || IsCurrentRequestCancelled()) return;
        // Cheap, sequential pages stay in the view only. Keep expensive
        // drawings immediately so the first zoom-out does not replay them.
        if (!tiled) {
            std::lock_guard lock(mutex);
            const auto key = std::pair{index, edge};
            if (std::find(doc.seen.begin(), doc.seen.end(), key) == doc.seen.end()) {
                const bool enlarged = edge >= 2048 && std::any_of(doc.seen.begin(), doc.seen.end(),
                    [=](const auto& prior) { return prior.first == index && prior.second && prior.second < edge; });
                doc.seen[doc.next_seen] = key;
                doc.next_seen = (doc.next_seen + 1) % doc.seen.size();
                if (!enlarged && !costly) return;
            }
        }
        try {
            auto page = std::make_shared<CachedPdfPage>();
            page->index = index;
            page->edge = edge;
            page->width = width;
            page->height = height;
            page->source_width = source_width;
            page->source_height = source_height;
            page->pixels = pixels;
            if (IsCurrentRequestCancelled()) return;
            std::lock_guard lock(mutex);
            auto& pages = tiled ? doc.tiles : doc.rasters;
            size_t bytes = pixels.size();
            for (const auto& p : pages) bytes += p->pixels.size();
            while (!pages.empty() && (bytes > budget || pages.size() >= (tiled ? 12u : 8u))) {
                bytes -= pages.back()->pixels.size();
                pages.pop_back();
            }
            pages.insert(pages.begin(), std::move(page));
            ++stats.page_stores;
            if (save) writer.Queue(*save, pages.front());
        } catch (const std::bad_alloc&) {
            // A completed render remains usable even without a cache slot.
        }
    }

    // PDFium is used serially on the host request thread. Transfer ownership
    // to the request until all progressive rendering and form callbacks end.
    // A cancelled or failed render closes its page instead of republishing it.
    FPDF_PAGE TakeParsed(CachedPdfDoc& doc, int index) {
        std::lock_guard lock(mutex);
        if (!doc.parsed || doc.parsed_index != index) return nullptr;
        ++stats.parsed_hits;
        doc.parsed_index = -1;
        return std::exchange(doc.parsed, nullptr);
    }

    static bool CanRetainParsed() {
        // The raster LRU cannot account for PDFium's object and image storage.
        PROCESS_MEMORY_COUNTERS_EX usage{};
        usage.cb = sizeof(usage);
        return GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&usage),
                                    sizeof(usage)) && usage.PrivateUsage <= kParsedPrivateLimit;
    }

    void KeepParsed(CachedPdfDoc& doc, int index, FPDF_PAGE& page) {
        if (!page || doc.mem_bytes.empty() || !doc.stamp.valid ||
            IsCurrentRequestCancelled() || !CanRetainParsed()) return;
        std::lock_guard lock(mutex);
        doc.DropParsed();
        doc.parsed = std::exchange(page, nullptr);
        doc.parsed_index = index;
        ++stats.parsed_stores;
    }

    void DropPages() {
        std::lock_guard lock(mutex);
        for (const auto& doc : entries) {
            doc->rasters.clear();
            doc->tiles.clear();
            doc->DropParsed();
        }
    }

    std::shared_ptr<CachedPdfDoc> Find(const std::wstring& path, const PreviewFileStamp& stamp,
                                       uint64_t change_time, bool mem_only) {
        std::lock_guard lock(mutex);
        for (const auto& entry : entries) {
            if (entry->path == path && entry->stamp == stamp && entry->change_time == change_time) {
                if (entry->reader && entry->reader->failed) continue;
                if (mem_only && entry->mem_bytes.empty()) continue;
                entry->last_used = ++use_seq;
                ++stats.hits;
                return entry;
            }
        }
        return nullptr;
    }

    static void Retire(std::shared_ptr<CachedPdfDoc> doc) {
        if (!doc->parsed) return;
        // Closing a vector drawing can destroy tens of thousands of objects.
        // Release its bitmap storage now, and close the detached in-memory
        // document after replying, before reading the next request.
        doc->rasters.clear();
        doc->tiles.clear();
        if (CanRetainParsed()) RequestCancelScope::ReleaseAtRequestEnd(std::move(doc));
    }

    void Insert(std::shared_ptr<CachedPdfDoc> doc_entry) {
        std::lock_guard lock(mutex);
        for (auto& existing : entries) {
            if (existing->path == doc_entry->path) {
                doc_entry->last_used = ++use_seq;
                Retire(std::exchange(existing, std::move(doc_entry)));
                ++stats.loads;
                return;
            }
        }
        if (entries.size() >= kMaxDocs) {
            auto victim = std::min_element(entries.begin(), entries.end(),
                [](const auto& a, const auto& b) { return a->last_used < b->last_used; });
            Retire(std::move(*victim));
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
        writer.Stop();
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
// Keep small documents in memory for repeated page requests. For scans and
// larger reports, let PDFium fetch just the referenced ranges on first open.
constexpr ULONGLONG kMemDocMaxBytes = 4ull * 1024 * 1024;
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
    std::unique_ptr<Reader> uncached_reader;
    ScopedReaderFile borrowed_file;
    // Close uncached PDFium documents while their reader and file are alive.
    UncachedDocOwner uncached_doc_owner;
    FPDF_DOCUMENT doc = nullptr;
    int pages = 0;
};

// A handle to an existing local file is required even for a disk hit.
// Never persist a remote, encrypted, temporary or recall-on-access document.
bool CanPersist(const std::wstring& path, const FILE_BASIC_INFO& basic) {
    if (!basic.ChangeTime.QuadPart ||
        (basic.FileAttributes & (FILE_ATTRIBUTE_ENCRYPTED | FILE_ATTRIBUTE_TEMPORARY |
                                 FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS |
                                 FILE_ATTRIBUTE_RECALL_ON_OPEN))) return false;
    const auto offset = path.starts_with(L"\\\\?\\") ? 4u : 0u;
    if (path.size() < offset + 3 || path[offset + 1] != L':' ||
        (path[offset + 2] != L'\\' && path[offset + 2] != L'/')) return false;
    const wchar_t drive[] = {path[offset], L':', L'\\', 0};
    return GetDriveTypeW(drive) == DRIVE_FIXED;
}

template <typename CancelPred>
bool AcquirePdfSession(PdfApi& api, const std::wstring& path, bool thumbnail,
                       ThumbnailBudget& budget, PdfTrace& trace, CancelPred&& cancelled_or_budget,
                       LoadedPdfSession& sess, std::wstring* error) {
    sess.uncached_doc_owner.api = &api;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (file == INVALID_HANDLE_VALUE) { SetError(error, L"pdf-open-failed"); return false; }
    sess.borrowed_file.owned_handle = file;
    const auto stamp = ReadPreviewFileStamp(file);
    FILE_BASIC_INFO basic{};
    if (stamp.valid && GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) == FALSE)
        basic = {};
    const auto change_time = static_cast<uint64_t>(basic.ChangeTime.QuadPart);
    if (stamp.valid) sess.cached_doc = DocCache().Find(path, stamp, change_time, thumbnail);
    if (sess.cached_doc) {
        sess.doc = sess.cached_doc->doc;
        sess.pages = sess.cached_doc->page_count;
        if (auto* reader = sess.cached_doc->reader.get()) {
            sess.borrowed_file.reader = reader;
            reader->file = file;
            reader->available = 0;
        }
        return true;
    }

    LARGE_INTEGER bytes{};
    if (stamp.valid) bytes.QuadPart = static_cast<LONGLONG>(stamp.size);
    if ((!stamp.valid && !GetFileSizeEx(file, &bytes)) || bytes.QuadPart < 8) {
        SetError(error, L"pdf-open-failed"); return false;
    }
    if (static_cast<ULONGLONG>(bytes.QuadPart) > kMaxPdfBytes) {
        SetError(error, L"pdf-too-large"); return false;
    }
    unsigned char head[1024]{};
    DWORD got = 0;
    if (!ReadFile(file, head, sizeof(head), &got, nullptr) || got < 5) {
        SetError(error, L"pdf-open-failed"); return false;
    }
    if (!HasPdfHeaderMarker(head, got)) {
        SetError(error, L"pdf-not-pdf"); return false;
    }

    if (!thumbnail && static_cast<ULONGLONG>(bytes.QuadPart) <= kMemDocMaxBytes && api.FPDF_LoadMemDocument_fn) {
        auto entry = std::make_shared<CachedPdfDoc>();
        entry->api = &api;
        entry->path = path;
        entry->stamp = stamp;
        entry->change_time = change_time;
        entry->local = stamp.valid && CanPersist(path, basic);
        entry->mem_bytes.resize(static_cast<size_t>(bytes.QuadPart));
        memcpy(entry->mem_bytes.data(), head, got);
        size_t total_read = got;
        bool read_ok = true;
        while (total_read < entry->mem_bytes.size()) {
            if (cancelled_or_budget()) return false;
            const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(
                1024u * 1024u, entry->mem_bytes.size() - total_read));
            DWORD n = 0;
            if (!ReadFile(file, entry->mem_bytes.data() + total_read, chunk, &n, nullptr) || !n) {
                read_ok = false; break;
            }
            total_read += n;
        }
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
        entry->stamp = stamp;
        entry->change_time = change_time;
        entry->local = stamp.valid && CanPersist(path, basic);
        // The file guard also touches this reader on early load errors.
        sess.cached_doc = entry;
        entry->reader = std::make_unique<Reader>();
        entry->reader->size = static_cast<unsigned long>(bytes.QuadPart);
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
        DocCache().Insert(std::move(entry));
        return true;
    }

    sess.uncached_doc_owner.trace = &trace;
    sess.uncached_reader = std::make_unique<Reader>();
    sess.uncached_reader->size = static_cast<unsigned long>(bytes.QuadPart);
    sess.uncached_reader->budget = &budget;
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

std::wstring ReadSinglePageText(PdfApi& api, const LoadedPdfSession& session, int page_index, bool* partial = nullptr,
                                std::wstring* geometry = nullptr) {
    const auto missing = [&] { if (partial) *partial = true; return std::wstring{}; };
    if (!api.FPDFText_LoadPage_fn || !api.FPDFText_ClosePage_fn ||
        !api.FPDFText_CountChars_fn || !api.FPDFText_GetText_fn) {
        return missing();
    }
    // Text and geometry extraction are synchronous and read-only. Keep the
    // current drawing available for zoom while indexing the rest of the file.
    const auto* entry = session.cached_doc.get();
    const auto saved = entry && entry->parsed_index == page_index ? entry->parsed : nullptr;
    FPDF_PAGE page = saved ? saved : api.FPDF_LoadPage_fn(session.doc, page_index);
    if (!page) return missing();
    struct PageGuard {
        PdfApi& api;
        FPDF_PAGE p;
        ~PageGuard() { if (p) api.FPDF_ClosePage_fn(p); }
    } pg{api, saved ? nullptr : page};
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
    // Grid thumbnails have a separate 128 MiB process-private budget.
    if (thumbnail) DocCache().DropPages();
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

    const bool tiled = !thumbnail && pdf_tile::IsRequest(page_index, max_edge);
    const auto tile = pdf_tile::Decode(page_index);
    if (tiled && (tile.page >= static_cast<UINT>(pages) || tile.cut_x > 6 || tile.cut_y > 6)) {
        SetError(error, L"pdf-page-failed");
        return false;
    }
    const int index = static_cast<int>(tiled ? tile.page : (std::min)(page_index, static_cast<UINT>(pages - 1)));
    const UINT edge = tiled ? tile.Edge() : (std::clamp)(max_edge ? max_edge : 256u, 16u, kMaxRenderEdge);
    const bool reusable = !thumbnail && edge >= 640 && sess.cached_doc && sess.cached_doc->stamp.valid;
    const bool persistent = reusable && !tiled && sess.cached_doc->local;
    const pdf_store::Key key{persistent ? sess.cached_doc->stamp : PreviewFileStamp{},
                             static_cast<UINT>(index), edge, persistent ? sess.cached_doc->change_time : 0};
    // PDFium rounds some signature form coordinates differently if the
    // bitmap origin moves. Always paint and cache the canonical cell. Crop
    // completed BGRA rows for transport only, keeping the full sampling bleed.
    const auto cell = tile.Whole();
    const bool cropped = tiled && (tile.cut_x || tile.cut_y);
    const UINT raster_id = tiled ? cell.Token() : static_cast<UINT>(index);
    const auto copy_border = [&](const std::vector<unsigned char>& whole) {
        width = tile.Width();
        height = tile.Height();
        stride = width * 4;
        pixels.resize(static_cast<size_t>(stride) * height);
        const auto src = whole.data() + ((tile.Y() - cell.Y()) * pdf_tile::kBitmap + tile.X() - cell.X()) * 4;
        for (UINT row = 0; row < height; ++row) {
            std::memcpy(pixels.data() + row * stride, src + row * pdf_tile::kBitmap * 4, stride);
        }
    };
    if (reusable) {
        if (const auto cached = DocCache().Page(*sess.cached_doc, raster_id, edge, tiled)) {
            if (cancelled_or_budget()) return false;
            if (cropped) {
                if (tile.X() >= cached->source_width || tile.Y() >= cached->source_height) {
                    SetError(error, L"pdf-page-failed");
                    return false;
                }
                copy_border(cached->pixels);
            } else {
                pixels = cached->pixels;
                width = cached->width;
                height = cached->height;
                stride = cached->width * 4;
            }
            if (cancelled_or_budget()) return false;
            source_width = cached->source_width;
            source_height = cached->source_height;
            if (page_count) *page_count = static_cast<UINT>(pages);
            trace.Log("page_cache_hit");
            return true;
        }
        pdf_store::Image saved;
        if (persistent && pdf_store::Load(key, saved)) {
            if (cancelled_or_budget()) return false;
            DocCache().Remember(*sess.cached_doc, raster_id, edge, saved.width, saved.height,
                                saved.source_width, saved.source_height, saved.pixels, true);
            if (cancelled_or_budget()) return false;
            pixels.swap(saved.pixels);
            width = saved.width;
            height = saved.height;
            stride = width * 4;
            source_width = saved.source_width;
            source_height = saved.source_height;
            if (page_count) *page_count = static_cast<UINT>(pages);
            trace.Log("page_disk_hit");
            return true;
        }
        if (cancelled_or_budget()) return false;
    }
    trace.Log("page_load_begin");
    const auto started = std::chrono::steady_clock::now();
    const auto retained = reusable ? DocCache().TakeParsed(*sess.cached_doc, index) : nullptr;
    FPDF_PAGE page = retained ? retained : api.FPDF_LoadPage_fn(doc, index);
    const auto loaded = std::chrono::steady_clock::now();
    trace.Log(retained ? "parsed_page_hit" : "page_load_end");
    struct PageOwner {
        PdfApi& api; FPDF_PAGE p; PdfTrace& trace;
        ~PageOwner() {
            if (p) api.FPDF_ClosePage_fn(p);
            trace.Log(p ? "page_released" : "page_retained");
        }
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

    const float scale = static_cast<float>(edge) / (std::max)(page_w, page_h);
    const int full_w = (std::max)(1, static_cast<int>(std::lround(page_w * scale)));
    const int full_h = (std::max)(1, static_cast<int>(std::lround(page_h * scale)));
    // Shift the whole page into a small bitmap. PDFium clips vector paths,
    // image data, annotations and form widgets to the same device rectangle.
    const int dx = tiled ? -cell.Left() : 0;
    const int dy = tiled ? -cell.Top() : 0;
    const int bw = tiled ? static_cast<int>(pdf_tile::kBitmap) : full_w;
    const int bh = tiled ? static_cast<int>(pdf_tile::kBitmap) : full_h;
    if (tiled) {
        if (tile.X() >= static_cast<UINT>(full_w) || tile.Y() >= static_cast<UINT>(full_h)) {
            source_width = source_height = 0;
            SetError(error, L"pdf-page-failed");
            return false;
        }
        source_width = static_cast<UINT>(full_w);
        source_height = static_cast<UINT>(full_h);
        trace.Log("tile_render");
    }

    trace.Log("bitmap_create_begin");
    // Give PDFium the final BGRA storage, already filled with white paper.
    // Keep it local until rendering completes: cancellation must never expose
    // partial pixels or free the buffer while PDFium still references it.
    const int pitch = bw * 4;
    std::vector<unsigned char> rendered(static_cast<size_t>(pitch) * bh, 0xff);
    FPDF_BITMAP bitmap = api.FPDFBitmap_CreateEx_fn(bw, bh, FPDFBitmap_BGRA, rendered.data(), pitch);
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
    trace.Log("render_begin");
    {
        IFSDK_PAUSE pause{1, ThumbnailBudget::Pause, &budget};
        struct RenderOwner {
            PdfApi& api; FPDF_PAGE page; PdfTrace& trace;
            ~RenderOwner() { api.FPDF_RenderPage_Close_fn(page); trace.Log("render_released"); }
        } render_owner{api, page, trace};
        const int render_flags = thumbnail ? (FPDF_ANNOT | FPDF_RENDER_LIMITEDIMAGECACHE) : FPDF_ANNOT;
        int status = api.FPDF_RenderPageBitmap_Start_fn(bitmap, page, dx, dy, full_w, full_h, 0, render_flags, &pause);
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

    if (cancelled_or_budget()) return false;
    const bool widgets = HasPageWidgets(api, page);
    if (widgets) {
        if (cancelled_or_budget()) return false;
        PdfWidgetLayer forms(api, doc, page, index);
        if (cancelled_or_budget()) return false;
        if (forms.handle) {
            // Use the same transform as the completed progressive page, before
            // opacity normalization, cache publication and bitmap handoff.
            api.FPDF_FFLDraw_fn(forms.handle, bitmap, page, dx, dy, full_w, full_h, 0,
                                thumbnail ? FPDF_RENDER_LIMITEDIMAGECACHE : 0);
            trace.Log("widgets_drawn");
        }
    }
    if (cancelled_or_budget()) return false;

    // Retain the opaque output contract, including translucent annotations.
    MakeOpaque(rendered);
    if (cancelled_or_budget()) return false;
    width = static_cast<UINT>(bw);
    height = static_cast<UINT>(bh);
    stride = static_cast<UINT>(pitch);
    if (reusable) {
        const bool dense = api.FPDFPage_CountObjects_fn && api.FPDFPage_CountObjects_fn(page) >= 512;
        // Nested forms and image-heavy pages can take multiple frames to
        // paint even with few top-level objects. Skip the timing heuristic
        // for tiny documents so scheduling stalls alone cannot admit them.
        const bool slow = sess.cached_doc->stamp.size >= 16u * 1024u &&
                          std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(48);
        const bool costly = dense || widgets || slow;
        DocCache().Remember(*sess.cached_doc, raster_id, edge, width, height, source_width, source_height,
                            rendered, costly, persistent && costly ? &key : nullptr, tiled);
        if (cancelled_or_budget()) return false;
        if (tiled || retained || dense || widgets || loaded - started >= std::chrono::milliseconds(8)) {
            DocCache().KeepParsed(*sess.cached_doc, index, page_owner.p);
        }
        if (cancelled_or_budget()) return false;
    }
    if (cropped) {
        copy_border(rendered);
        if (cancelled_or_budget()) return false;
    } else {
        pixels.swap(rendered);
    }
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
    if (cancelled()) return false;
    LoadedPdfSession sess;
    std::wstring err;
    if (!AcquirePdfSession(api, path, false, budget, trace, cancelled, sess, &err) || !sess.doc || sess.pages <= 0) {
        return false;
    }
    if ((token & ~kPdfGeometryPageMask) == kPdfGeometryToken) {
        const uint32_t page = token & kPdfGeometryPageMask;
        if (page >= static_cast<uint32_t>(sess.pages)) return false;
        out = L"PULSEPDFG\t1\n";
        ReadSinglePageText(api, sess, static_cast<int>(page), nullptr, &out);
        if (cancelled()) { out.clear(); return false; }
        return true;
    }
    const bool initial = token == kPdfTextIndexToken;
    const bool continuation = (token & ~kPdfGeometryPageMask) == kPdfTextContinueToken;
    const bool batch = (token & ~kPdfGeometryPageMask) == kPdfTextBatchToken;
    if (!initial && !continuation && !batch) {
        const int idx = static_cast<int>((std::min)(token, static_cast<uint32_t>(sess.pages - 1)));
        out = ReadSinglePageText(api, sess, idx);
        if (cancelled()) { out.clear(); return false; }
        return true;
    }

    const int start = initial ? 0 : static_cast<int>(token & kPdfGeometryPageMask);
    if (start >= sess.pages || (batch && start >= static_cast<int>(kPdfTextPrefixPages))) return false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(12);
    out = L"PULSEPDFT\t1\n";
    if (initial || (batch && start == 0)) {
        uint32_t emitted_bookmarks = 0;
        AppendBookmarkTree(api, sess.doc, nullptr, 0, sess.pages, emitted_bookmarks, out);
    }
    int limit_pages = (std::min)(sess.pages, continuation ? start + static_cast<int>(kPdfTextContinuePages)
                                                             : static_cast<int>(kPdfTextPrefixPages));
    if (batch) limit_pages = (std::min)(limit_pages, start + static_cast<int>(kPdfTextBatchPages));
    const size_t limit_chars = continuation ? 128u * 1024u : kPdfTextPrefixChars;
    int p = start;
    bool partial = false;
    for (; p < limit_pages && (p == start || out.size() < limit_chars); ++p) {
        if (IsCurrentRequestCancelled()) {
            out.clear();
            return false;
        }
        // Yield only at complete page boundaries. N below always names the
        // first unread page, including for image-only pages and slow fonts.
        if (!initial && p != start && std::chrono::steady_clock::now() >= deadline) break;
        bool page_incomplete = false;
        const auto page_text = ReadSinglePageText(api, sess, p, &page_incomplete);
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
