#include "git_pack_bridge.h"
#include "git_pack.h"
#include "../common/git_status_abi.h"

#include <bit>
#include <filesystem>
#include <memory>
#include <utility>

namespace pulse::app {
namespace {

// Each call owns both a verified-file lease and a module reference. No entry
// point outlives its module, even while other workers are finishing operations.
class GitModule {
public:
    GitModule() {
        const auto path = LocateGitPackLibrary(&lease_);
        if (lease_ && !path.empty() && std::filesystem::path(path).is_absolute())
            module_ = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    GitModule(const GitModule&) = delete;
    GitModule& operator=(const GitModule&) = delete;
    ~GitModule() { if (module_) FreeLibrary(module_); }

    template<class Entry>
    Entry Resolve(const char* name) const noexcept {
        return module_ ? std::bit_cast<Entry>(GetProcAddress(module_, name)) : nullptr;
    }

private:
    std::shared_ptr<void> lease_;
    HMODULE module_ = nullptr;
};

BOOL WINAPI ReceiveRoot(void* context, const wchar_t* root) noexcept {
    if (!root || !*root) return FALSE;
    try {
        static_cast<std::wstring*>(context)->assign(root);
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}

BOOL WINAPI ReceiveHeader(void* context, const git_pack::StatusHeaderV1* header) noexcept {
    if (!header || header->size != sizeof(*header) || !header->branch || !header->head || !header->upstream)
        return FALSE;
    try {
        auto& status = *static_cast<GitRepoStatus*>(context);
        status.branch = header->branch;
        status.head = header->head;
        status.upstream = header->upstream;
        status.ahead = header->ahead;
        status.behind = header->behind;
        status.changed = header->changed;
        status.files.reserve(header->files);
        status.dirs.reserve(header->directories);
        status.dir_counts.reserve(header->directories);
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}

BOOL WINAPI ReceiveEntry(void* context, const wchar_t* path, BYTE mark, int count, BOOL untracked) noexcept {
    if (!path || !*path || !mark || mark > static_cast<BYTE>(ui::GitMark::Conflict) || count < 0) return FALSE;
    try {
        auto& status = *static_cast<GitRepoStatus*>(context);
        if (!count) {
            status.files.emplace(path, static_cast<ui::GitMark>(mark));
        } else {
            status.dirs.emplace(path, static_cast<ui::GitMark>(mark));
            status.dir_counts.emplace(path, count);
            if (untracked) status.untracked_dirs.emplace(path);
        }
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}

} // namespace

GitRunResult RunGit(const std::wstring& cwd, const std::wstring& args, DWORD timeout_ms, bool merge_stderr) {
    const GitModule module;
    const auto run = module.Resolve<git_pack::RunV1>(git_pack::kEntryPoint);
    return git_bridge::Invoke(run, cwd, args, timeout_ms, merge_stderr);
}

std::wstring FindGitRoot(const std::wstring& path) {
    if (path.empty() || path.find(L'\0') != std::wstring::npos) return {};
    const GitModule module;
    const auto find = module.Resolve<git_pack::FindRootV1>(git_pack::kFindRootEntry);
    if (!find) return {};
    std::wstring result;
    const git_pack::RootRequestV1 request{sizeof(git_pack::RootRequestV1), path.c_str(), &result, ReceiveRoot};
    if (!find(&request)) return {};
    return result;
}

bool ReadGitPackStatus(const std::wstring& root, DWORD timeout_ms, GitRepoStatus& status) {
    if (root.empty() || root.find(L'\0') != std::wstring::npos) return false;
    const GitModule module;
    const auto read = module.Resolve<git_pack::ReadStatusV1>(git_pack::kReadStatusEntry);
    if (!read) return false;
    GitRepoStatus snapshot;
    snapshot.root = root;
    const git_pack::StatusRequestV1 request{sizeof(git_pack::StatusRequestV1), root.c_str(), timeout_ms,
                                            &snapshot, ReceiveHeader, ReceiveEntry};
    if (!read(&request)) return false;
    status = std::move(snapshot);
    return true;
}

} // namespace pulse::app
