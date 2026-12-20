#pragma once
// Read-only Windows tree comparison. Call on a worker, e.g. App::RunTask.
// This is direct file I/O by a trusted DLL. Use only explicitly selected
// filesystem roots. No host interface or UI calls are made on the worker.
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::sdk {
enum class TreeDifference {
    Same, LeftOnly, RightOnly, Type, Content, Metadata, ReparsePoint,
    Offline, Ambiguous, Changed, ReadError, Limit
};

struct TreeEntry {
    std::wstring relative; // UTF-16, owned, relative to the selected roots
    TreeDifference difference{};
    DWORD error = ERROR_SUCCESS;
    bool directory = false;
};

struct TreeProgress {
    uint64_t visited = 0, compared = 0, bytesRead = 0;
    uint64_t different = 0, unresolved = 0;
    bool cancelled = false;
    bool Complete() const noexcept { return !cancelled && unresolved == 0; }
    bool Equal() const noexcept { return Complete() && different == 0; }
};

struct TreeCompareOptions {
    bool contents = true;      // false: compare file length and last write time
    bool recursive = true;
    bool caseSensitive = false;
    uint32_t maxDepth = 128;   // safety bound for handles and recursion
    uint64_t maxEntries = 1000000; // counted across both input trees
    std::function<bool(const TreeProgress&)> cancel;
    std::function<void(const TreeEntry&)> visit; // borrowed until callback returns
};

namespace tree_compare_detail {
struct Close {
    void operator()(void* handle) const noexcept { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
struct EndFind {
    void operator()(void* handle) const noexcept { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
};
using File = std::unique_ptr<void, Close>;
using Info = BY_HANDLE_FILE_INFORMATION;
inline bool Directory(DWORD attrs) noexcept { return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0; }
inline bool Offline(DWORD attrs) noexcept {
    // Includes FILE_ATTRIBUTE_RECALL_ON_OPEN / RECALL_ON_DATA_ACCESS on older SDKs.
    return (attrs & (FILE_ATTRIBUTE_OFFLINE | 0x40000u | 0x400000u)) != 0;
}
inline bool SameTime(FILETIME a, FILETIME b) noexcept { return CompareFileTime(&a, &b) == 0; }
inline uint64_t Size(const Info& i) noexcept {
    return (uint64_t(i.nFileSizeHigh) << 32) | i.nFileSizeLow;
}
inline bool Unchanged(HANDLE file, const Info& before) noexcept {
    Info after{};
    return GetFileInformationByHandle(file, &after) && Size(before) == Size(after) &&
        before.dwFileAttributes == after.dwFileAttributes && SameTime(before.ftLastWriteTime, after.ftLastWriteTime);
}
struct Less {
    bool sensitive;
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        const auto order = CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, !sensitive);
        if (!order) throw GetLastError();
        return order == CSTR_LESS_THAN;
    }
};
struct Item {
    std::wstring name;
    DWORD attrs = 0;
    uint64_t size = 0;
    FILETIME time{};
};
struct Pair { Item items[2]; bool collision = false; };
using Children = std::map<std::wstring, Pair, Less>;

class Scan {
    static constexpr DWORD block = 256 * 1024;
    const TreeCompareOptions& options_;
    TreeProgress state_;
    std::vector<unsigned char> buffer_;
    bool stopped_ = false;
    bool Stop() {
        if (!stopped_ && options_.cancel && options_.cancel(state_)) stopped_ = state_.cancelled = true;
        return stopped_;
    }
    void Emit(const std::wstring& relative, TreeDifference kind, DWORD error = 0, bool directory = false) {
        if (stopped_) return;
        switch (kind) {
        case TreeDifference::Same: break;
        case TreeDifference::LeftOnly: case TreeDifference::RightOnly:
        case TreeDifference::Content: case TreeDifference::Type: case TreeDifference::Metadata:
            ++state_.different; break;
        default: ++state_.unresolved; break;
        }
        if (options_.visit) options_.visit({relative, kind, error, directory});
    }
    bool Allowed(const std::wstring& relative, DWORD attrs) {
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT)
            Emit(relative, TreeDifference::ReparsePoint, ERROR_CANT_ACCESS_FILE, Directory(attrs));
        else if (Offline(attrs))
            Emit(relative, TreeDifference::Offline, ERROR_FILE_OFFLINE, Directory(attrs));
        else return true;
        return false;
    }
    // Hold every ancestor without FILE_SHARE_DELETE. Do not follow a link
    // substituted between enumeration and open. No write sharing for files.
    bool Open(const std::wstring& path, const std::wstring& relative, bool directory,
              File& file, Info& info, const Item* expected = nullptr) {
        if (Stop()) return false;
        const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_FLAG_SEQUENTIAL_SCAN);
        file.reset(CreateFileW(path.c_str(), directory || !options_.contents ? FILE_READ_ATTRIBUTES : GENERIC_READ,
            directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ, nullptr, OPEN_EXISTING, flags, nullptr));
        if (file.get() == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.get(), &info)) {
            Emit(relative, TreeDifference::ReadError, GetLastError(), directory);
            return false;
        }
        if (!Allowed(relative, info.dwFileAttributes)) return false;
        if (Directory(info.dwFileAttributes) != directory ||
            // NTFS directory enumeration can return stale duplicated timestamps.
            // The handle, not the cached directory entry, starts the read interval.
            (expected && !directory && expected->size != Size(info))) {
            Emit(relative, TreeDifference::Changed, ERROR_RETRY, directory);
            return false;
        }
        return true;
    }
    bool Root(std::wstring& path, std::vector<File>& locks, Info& info) {
        const auto invalid = [this] { Emit({}, TreeDifference::ReadError, ERROR_INVALID_NAME, true); return false; };
        if (path.empty() || path.size() >= 32760 || path.find(L'\0') != path.npos) return invalid();
        std::replace(path.begin(), path.end(), L'/', L'\\');
        if (path.starts_with(L"\\\\?\\UNC\\")) path = L"\\\\" + path.substr(8);
        else if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
        const bool unc = path.starts_with(L"\\\\");
        const bool drive = path.size() >= 3 && path[1] == L':' && path[2] == L'\\' &&
            ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z'));
        if (!drive && !unc) return invalid();
        while (path.size() > 3 && path.back() == L'\\') path.pop_back();
        std::wstring part = drive ? L"\\\\?\\" + path.substr(0, 3) : L"\\\\?\\UNC\\";
        size_t pos = drive ? 3 : 2;
        auto next = [&] {
            auto end = path.find(L'\\', pos);
            auto name = path.substr(pos, end - pos);
            if (name.empty() || name == L"." || name == L".." || name.find_first_of(L":*?\"<>|") != name.npos)
                return false;
            if (part.back() != L'\\') part += L'\\';
            part += name;
            pos = end == path.npos ? path.size() : end + 1;
            return true;
        };
        if (unc && (!next() || !next())) return invalid();
        for (;;) {
            locks.emplace_back();
            if (!Open(part, {}, true, locks.back(), info)) return false;
            if (pos == path.size()) break;
            if (!next()) return invalid();
        }
        if (part.back() == L'\\') part.pop_back();
        path = std::move(part);
        return true;
    }
    bool List(const std::wstring& path, const std::wstring& relative, int side, Children& children) {
        if (path.empty()) return true;
        WIN32_FIND_DATAW data{};
        std::unique_ptr<void, EndFind> search(FindFirstFileExW((path + L"\\*").c_str(), FindExInfoBasic,
            &data, FindExSearchNameMatch, nullptr, 0));
        if (search.get() == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND) return true;
            Emit(relative, TreeDifference::ReadError, error, true);
            return false;
        }
        do {
            if (Stop()) return false;
            std::wstring name(data.cFileName);
            if (name == L"." || name == L"..") continue;
            if (state_.visited == options_.maxEntries) {
                Emit(relative, TreeDifference::Limit, ERROR_TOO_MANY_NAMES, true);
                stopped_ = true;
                return false;
            }
            ++state_.visited;
            auto& pair = children[name];
            auto& item = pair.items[side];
            if (!item.name.empty()) pair.collision = true;
            else item = {std::move(name), data.dwFileAttributes,
                (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow, data.ftLastWriteTime};
        } while (FindNextFileW(search.get(), &data));
        const DWORD error = GetLastError();
        if (error == ERROR_NO_MORE_FILES) return true;
        Emit(relative, TreeDifference::ReadError, error, true);
        return false;
    }
    void CompareFiles(const std::wstring& relative, const File (&files)[2], const Info (&info)[2]) {
        ++state_.compared;
        auto kind = TreeDifference::Same;
        if (!options_.contents) {
            if (Size(info[0]) != Size(info[1]) || !SameTime(info[0].ftLastWriteTime, info[1].ftLastWriteTime))
                kind = TreeDifference::Metadata;
        } else if (Size(info[0]) != Size(info[1])) kind = TreeDifference::Content;
        else {
            uint64_t remaining = Size(info[0]);
            if (remaining && buffer_.empty()) buffer_.resize(block * 2);
            while (remaining) {
                if (Stop()) return;
                const DWORD n = static_cast<DWORD>((std::min)(remaining, uint64_t(block)));
                for (int i = 0; i != 2; ++i) {
                    DWORD got = 0;
                    if (!ReadFile(files[i].get(), buffer_.data() + i * block, n, &got, nullptr)) {
                        Emit(relative, TreeDifference::ReadError, GetLastError()); return;
                    }
                    if (got != n) { Emit(relative, TreeDifference::Changed, ERROR_RETRY); return; }
                    state_.bytesRead += got;
                }
                if (std::memcmp(buffer_.data(), buffer_.data() + block, n)) { kind = TreeDifference::Content; break; }
                remaining -= n;
            }
        }
        if (!Unchanged(files[0].get(), info[0]) || !Unchanged(files[1].get(), info[1]))
            Emit(relative, TreeDifference::Changed, ERROR_RETRY);
        else if (!Stop()) Emit(relative, kind);
    }
    void Walk(const std::wstring (&paths)[2], const std::wstring& parent, uint32_t depth) {
        if (Stop()) return;
        Children children(Less{options_.caseSensitive});
        if (!List(paths[0], parent, 0, children) || !List(paths[1], parent, 1, children)) return;
        for (const auto& [name, pair] : children) {
            if (Stop()) return;
            const auto relative = parent.empty() ? name : parent + L"\\" + name;
            const auto& a = pair.items[0];
            const auto& b = pair.items[1];
            const bool both = !a.name.empty() && !b.name.empty();
            const bool dir = Directory(a.attrs | b.attrs);
            if (pair.collision) { Emit(relative, TreeDifference::Ambiguous, ERROR_DUP_NAME, dir); continue; }
            if (!Allowed(relative, a.attrs | b.attrs)) continue;
            if (both && Directory(a.attrs) != Directory(b.attrs)) { Emit(relative, TreeDifference::Type); continue; }
            std::wstring full[2];
            File files[2];
            Info info[2]{};
            bool valid = true;
            for (int i = 0; i != 2; ++i) {
                const auto& item = pair.items[i];
                if (item.name.empty()) continue;
                full[i] = paths[i] + L"\\" + item.name;
                if (!Open(full[i], relative, dir, files[i], info[i], &item)) { valid = false; break; }
            }
            if (!valid) continue;
            if (!both) Emit(relative, a.name.empty() ? TreeDifference::RightOnly : TreeDifference::LeftOnly, 0, dir);
            else if (!dir) CompareFiles(relative, files, info);
            if (!dir) continue;
            if (options_.recursive) {
                if (depth >= (std::min)(options_.maxDepth, 256u)) {
                    Emit(relative, TreeDifference::Limit, ERROR_DIRECTORY, true);
                    continue;
                }
                Walk(full, relative, depth + 1);
            }
            for (int i = 0; i != 2; ++i) {
                if (files[i] && !Unchanged(files[i].get(), info[i])) {
                    Emit(relative, TreeDifference::Changed, ERROR_RETRY, true);
                    break;
                }
            }
        }
    }
public:
    explicit Scan(const TreeCompareOptions& options) : options_(options) {}
    TreeProgress Run(std::wstring left, std::wstring right) {
        std::wstring paths[2]{std::move(left), std::move(right)};
        std::vector<File> locks[2];
        Info info[2]{};
        if (Root(paths[0], locks[0], info[0]) && Root(paths[1], locks[1], info[1])) {
            Walk(paths, {}, 0);
            for (int i = 0; i != 2; ++i) {
                if (!Unchanged(locks[i].back().get(), info[i])) {
                    Emit({}, TreeDifference::Changed, ERROR_RETRY, true);
                    break;
                }
            }
        }
        return state_;
    }
};
} // namespace tree_compare_detail

// Not a filesystem snapshot. Failures and skipped links never count as equal.
// A callback that throws aborts the scan and unwinds all handles.
inline TreeProgress CompareTrees(std::wstring left, std::wstring right, const TreeCompareOptions& options = {}) {
    return tree_compare_detail::Scan(options).Run(std::move(left), std::move(right));
}
} // namespace pulse::sdk
