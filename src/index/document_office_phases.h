#pragma once
#include "document_metrics.h"
#include <cwchar>
#include <iterator>

namespace pulse::index::office_phase {
// Diagnostics only: no file path, query, extracted text or control fields.
// One parent and one writer per worker. An old or uninstrumented peer simply
// leaves the page absent/empty. Neither side waits for the other.
enum class Phase : unsigned {
    Main = 0, Com, Ready, Open, Package, PartSet, Enumerator, Walk, Parse, Reply, Cleanup, Completion, PartsDone, Extracted, Count
};
inline constexpr auto count = static_cast<unsigned>(Phase::Count);
inline constexpr DWORD magic = 0x3246504f;
struct alignas(8) Page { DWORD signature, reserved; volatile LONG64 mark[count]; };
static_assert(sizeof(Page) <= 256);
inline bool PageName(HANDLE process, DWORD pid, wchar_t (&name)[96]) noexcept {
    FILETIME birth{}, a{}, b{}, c{};
    if (!GetProcessTimes(process, &birth, &a, &b, &c)) return false;
    return swprintf_s(name, std::size(name), L"Local\\Pulse.OfficePhases.%08lx.%08lx%08lx",
        pid, birth.dwHighDateTime, birth.dwLowDateTime) > 0;
}

class PageView {
public:
    PageView() = default;
    PageView(const PageView&) = delete;
    PageView& operator=(const PageView&) = delete;
    ~PageView() { Close(); }
    void Close() noexcept {
        if (page_) UnmapViewOfFile(page_);
        if (map_) CloseHandle(map_);
        page_ = nullptr; map_ = nullptr;
    }
protected:
    void Map(HANDLE section) noexcept {
        map_ = section;
        if (map_) page_ = static_cast<Page*>(MapViewOfFile(map_, FILE_MAP_WRITE, 0, 0, sizeof(Page)));
        if (!page_) Close();
    }
    HANDLE map_ = nullptr;
    Page* page_ = nullptr;
};

inline thread_local Page* writer = nullptr;
inline void Mark(Phase phase) noexcept {
    if (writer) InterlockedExchange64(&writer->mark[static_cast<unsigned>(phase)], DocumentMicros());
}
class ChildView : private PageView {
public:
    void Attach(uint64_t entered_us) noexcept {
        wchar_t name[96]{};
        if (PageName(GetCurrentProcess(), GetCurrentProcessId(), name))
            Map(OpenFileMappingW(FILE_MAP_WRITE, FALSE, name));
        if (page_ && page_->signature != magic) Close();
        writer = page_;
        if (writer) InterlockedExchange64(&writer->mark[static_cast<unsigned>(Phase::Main)], entered_us);
    }
    void EnableFile(bool enabled) noexcept { writer = enabled ? page_ : nullptr; }
    ~ChildView() { writer = nullptr; }
};
}
