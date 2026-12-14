#pragma once
#include "content_index.h"
#include "content_timing.h"
#include <optional>

namespace pulse::index {
struct ContentTaskCache {
    std::function<std::wstring(const std::wstring &)> version;
    std::function<bool(const std::wstring &)> excluded;
    std::function<bool(const std::wstring &, uint64_t, uint64_t, const std::wstring &)> fresh;
    bool native_version = false;
    // Cached files can validate metadata and identity using a single handle.
    std::wstring (*probe)(const std::wstring&, uint64_t*, uint64_t*) = nullptr;
    // Called on reader threads, only after checking that the file hasn't changed.
    std::function<void(const std::wstring&, uint64_t, uint64_t, const std::wstring&, std::wstring_view)> unmatched{};
    std::function<bool(const std::wstring&, uint64_t, uint64_t, const std::wstring&, std::wstring&)> read_cached{};
};
using ContentTaskReader = std::function<bool(const std::wstring &, uint64_t, std::wstring &, uint64_t &, DWORD *,
                                             text::Encoding, const std::function<bool()> &)>;
// Callbacks run only on the calling thread. Only the optional session cache retains complete bodies.
bool RunContentTaskSupplement(const ContentIndexConfig &, const ContentSearchRequest &, const std::atomic<bool> &,
                              const ContentTaskCache &, ContentSearchProgress, size_t initial_hits,
                              ContentBatchCallback, ContentTaskReader reader = {}, ContentTiming* timing = nullptr,
                              ContentSessionOfficeCache* session_office = nullptr);
} // namespace pulse::index
