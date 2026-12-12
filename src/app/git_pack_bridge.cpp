#include "git_pack_bridge.h"
#include "git_pack.h"

#include <bit>
#include <filesystem>
#include <memory>

namespace pulse::app {

GitRunResult RunGit(const std::wstring& cwd, const std::wstring& args, DWORD timeout_ms, bool merge_stderr) {
    // Hold the verified file across loading, the call and unloading. Each
    // concurrent worker owns a module reference; no stale pointer survives
    // removal or repair. Never search the app, working directory or PATH.
    std::shared_ptr<void> lease;
    const auto path = LocateGitPackLibrary(&lease);
    if (!lease || path.empty() || !std::filesystem::path(path).is_absolute()) return {};
    const auto module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return {};
    struct Unload {
        HMODULE handle;
        ~Unload() { FreeLibrary(handle); }
    } unload{module};
    const auto run = std::bit_cast<git_pack::RunV1>(GetProcAddress(module, git_pack::kEntryPoint));
    return git_bridge::Invoke(run, cwd, args, timeout_ms, merge_stderr);
}

} // namespace pulse::app
