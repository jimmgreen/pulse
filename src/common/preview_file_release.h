#pragma once
#include "path_utils.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pulse::preview_file {
// In-process FFmpeg readers only: never signal another application or a
// native MF reader. No file is opened on the no-match transfer hot path.
struct Reader {
    std::wstring key;
    std::function<void()> interrupt;
    std::shared_future<void> released;
    inline static std::atomic<unsigned> count{0};
    ~Reader() { count.fetch_sub(1, std::memory_order_release); }
};
struct Mutation { std::vector<std::wstring> names; };
using MutationGuard = std::shared_ptr<Mutation>;
namespace detail {
inline std::mutex mutex;
inline std::vector<std::weak_ptr<Reader>> readers;
inline std::vector<std::weak_ptr<Mutation>> mutations;
inline std::wstring Key(const std::wstring& file) {
    auto name = path::StripExtendedPathPrefix(file);
    std::replace(name.begin(), name.end(), L'/', L'\\');
    return name;
}
inline bool SameObject(const std::wstring& a, const std::wstring& b) {
    if (a == b) return true;
    // Case-sensitive directories may contain both Clip.mkv and clip.mkv.
    // Only resolve case aliases on a collision, outside the registry mutex.
    const auto identity = [](const std::wstring& name, BY_HANDLE_FILE_INFORMATION& id) {
        const auto api_name = path::ExtendForApi(name);
        HANDLE h = CreateFileW(api_name.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        const bool ok = GetFileInformationByHandle(h, &id) != FALSE;
        CloseHandle(h);
        return ok && (id.nFileIndexHigh || id.nFileIndexLow);
    };
    BY_HANDLE_FILE_INFORMATION left{}, right{};
    return identity(a, left) && identity(b, right) && left.dwVolumeSerialNumber == right.dwVolumeSerialNumber &&
        left.nFileIndexHigh == right.nFileIndexHigh && left.nFileIndexLow == right.nFileIndexLow;
}
}

// A null result means this exact path is already being mutated. Registration
// is made by the playback worker before it opens either FFmpeg input process.
inline std::shared_ptr<Reader> Register(const std::wstring& file, std::function<void()> interrupt,
                                        std::shared_future<void> released) {
    auto key = detail::Key(file);
    std::lock_guard lock(detail::mutex);
    std::erase_if(detail::mutations, [](const auto& w) { return w.expired(); });
    for (const auto& w : detail::mutations) if (auto m = w.lock(); m &&
        std::find(m->names.begin(), m->names.end(), key) != m->names.end()) return {};
    std::erase_if(detail::readers, [](const auto& w) { return w.expired(); });
    auto reader = std::make_shared<Reader>();
    Reader::count.fetch_add(1, std::memory_order_release);
    reader->key = std::move(key);
    reader->interrupt = std::move(interrupt);
    reader->released = std::move(released);
    detail::readers.emplace_back(reader);
    return reader;
}

// Operation worker, after conflict resolution. Probe DELETE access without
// changing the file; a short preview which already released its input stays
// alive. Bounded wait is for the matching readers only (including waveOut and
// their children). Ordinary filesystem errors continue on the original path.
inline MutationGuard ForMutation(const std::wstring& file) {
    if (!Reader::count.load(std::memory_order_acquire)) return {};
    const auto key = detail::Key(file);
    std::vector<std::shared_ptr<Reader>> readers;
    {
        std::lock_guard lock(detail::mutex);
        for (const auto& w : detail::readers)
            if (auto r = w.lock(); r && path::EqualInsensitive(r->key, key)) readers.push_back(std::move(r));
    }
    std::erase_if(readers, [&](const auto& r) { return !detail::SameObject(r->key, key); });
    if (readers.empty()) return {};
    const auto api_file = path::ExtendForApi(file);
    HANDLE h = CreateFileW(api_file.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return {}; }
    if (GetLastError() != ERROR_SHARING_VIOLATION) return {};

    auto guard = std::make_shared<Mutation>();
    guard->names.push_back(key);
    for (const auto& r : readers) if (r->key != key) guard->names.push_back(r->key);
    {
        std::lock_guard lock(detail::mutex);
        // Include new sessions which registered the same verified spelling
        // between checking DELETE access and fencing new opens.
        readers.clear();
        for (const auto& w : detail::readers)
            if (auto r = w.lock(); r && std::find(guard->names.begin(), guard->names.end(), r->key) != guard->names.end())
                readers.push_back(std::move(r));
        if (readers.empty()) return {};
        std::erase_if(detail::mutations, [](const auto& w) { return w.expired(); });
        detail::mutations.emplace_back(guard);
    }
    for (const auto& r : readers) r->interrupt();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (const auto& r : readers) r->released.wait_until(deadline);
    return guard;
}
} // namespace pulse::preview_file
