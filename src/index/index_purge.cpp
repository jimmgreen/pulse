#include "index_purge.h"
#include "index_artifact_paths.h"
#include "index_directory_security.h"
#include "search_pack/semantic_file.h"

namespace pulse::index {
namespace {

namespace fs = std::filesystem;

bool Missing(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool IsChangeJournal(std::wstring_view name) {
    constexpr std::wstring_view prefix = L"changes-s-1-";
    if (!name.starts_with(prefix)) return false;
    const size_t extension = name.find(L'.', prefix.size());
    if (extension == std::wstring_view::npos) return false;
    const auto suffix = name.substr(extension);
    if (suffix != L".bin" && suffix != L".bin.tmp" && suffix != L".bin.log") return false;
    const auto sid = name.substr(prefix.size(), extension - prefix.size());
    return !sid.empty() && sid.front() != L'-' && sid.back() != L'-' &&
        sid.find(L"--") == std::wstring_view::npos && sid.find_first_not_of(L"0123456789-") == std::wstring_view::npos;
}

bool IsNetworkIndexFile(std::wstring_view name) {
    constexpr std::wstring_view prefix = L"network-";
    constexpr size_t hash_end = prefix.size() + 16;
    if (name.size() <= hash_end || !name.starts_with(prefix) ||
        !artifact_paths::HexId(name.substr(prefix.size(), 16))) return false;
    const auto tail = name.substr(hash_end);
    return tail == L".bin" || tail == L".bin.tmp" ||
        tail == L"-0.bin" || tail == L"-0.bin.tmp" || tail == L"-1.bin" || tail == L"-1.bin.tmp" ||
        tail == L".bin.build.records.tmp" || tail == L".bin.build.pool.tmp";
}

bool IsIndexFile(const std::vector<std::wstring>& parts, IndexPurgeScope scope) {
    if (artifact_paths::IsFilenameIndexFile(parts)) return true;
    if (parts.size() == 1) return IsChangeJournal(parts[0]);
    if (scope != IndexPurgeScope::User || parts.size() != 2) return false;
    const auto& name = parts[1];
    if (parts[0] == L"networkindex") return IsNetworkIndexFile(name);
    return parts[0] == L"contentindex" &&
        (name == enhanced::kVectorFile || name == L"content-v1.sqlite" || name == L"content-v1.sqlite-wal" || name == L"content-v1.sqlite-shm" ||
         name == L"content-v1.sqlite-journal" || name == L"content-v1.sqlite.status");
}

bool DeleteIndexFile(const fs::path& path, bool vector_cache) {
    const HANDLE file = CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES | (vector_cache ? FILE_READ_DATA : 0),
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return Missing(GetLastError());

    BY_HANDLE_FILE_INFORMATION info{};
    bool ok = GetFileInformationByHandle(file, &info) != FALSE;
    if (ok && GetFileType(file) == FILE_TYPE_DISK && info.nNumberOfLinks == 1 &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        (!vector_cache || enhanced::HasVectorHeader(file))) {
        // Delete the validated handle, so replacing the path cannot redirect the delete.
        FILE_DISPOSITION_INFO disposition{TRUE};
        ok = SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
    }
    CloseHandle(file);
    return ok;
}

bool PurgeDirectory(const fs::path& root, const fs::path& relative, IndexPurgeScope scope) {
    const auto directory = relative.empty() ? root : root / relative;
    PrivateIndexDirectoryLock lock;
    if (!lock.Acquire(directory)) return false;

    WIN32_FIND_DATAW data{};
    struct Search {
        HANDLE handle;
        ~Search() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
    } search{FindFirstFileExW((directory / L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0)};
    if (search.handle == INVALID_HANDLE_VALUE) return Missing(GetLastError());

    bool complete = true;
    do {
        const std::wstring_view name = data.cFileName;
        if (name == L"." || name == L".." || (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const auto child = relative / data.cFileName;
        const auto parts = artifact_paths::LowerParts(child);
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            const bool user_index = scope == IndexPurgeScope::User && parts.size() == 1 &&
                (parts[0] == L"networkindex" || parts[0] == L"contentindex");
            if (user_index || artifact_paths::IsShardDirectory(parts))
                complete = PurgeDirectory(root, child, scope) && complete;
        } else if (IsIndexFile(parts, scope)) {
            complete = DeleteIndexFile(root / child, parts.back() == enhanced::kVectorFile) && complete;
        }
    } while (FindNextFileW(search.handle, &data));
    return GetLastError() == ERROR_NO_MORE_FILES && complete;
}

} // namespace

bool PurgeIndexArtifacts(const std::wstring& directory, IndexPurgeScope scope) {
    auto root = fs::path(directory).lexically_normal().make_preferred();
    if (!root.is_absolute() || root.root_name().native().size() != 2) return false;
    while (root != root.root_path() && root.filename().empty()) root = root.parent_path();
    if (root == root.root_path()) return false;
    if (GetFileAttributesW(root.c_str()) == INVALID_FILE_ATTRIBUTES) return Missing(GetLastError());
    return PurgeDirectory(root, {}, scope);
}

} // namespace pulse::index
