#include "../app/git_pack.h"
#include "../app/git_status.h"
#include "../app/pack_installer.h"
#include "../common/preview_packs.h"
#include "../common/utf8_file.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

using namespace pulse;
using namespace pulse::app;
namespace fs = std::filesystem;

int wmain(int argc, wchar_t** argv) {
    unsigned passed = 0, failed = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        ok ? ++passed : ++failed;
    };
    wchar_t module[32768]{};
    const DWORD n = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
    if (!n || n >= std::size(module)) return 2;
    const fs::path bin = fs::path(module).parent_path();
    const fs::path assets = argc > 1 ? fs::path(argv[1]) : bin / L"git-pack";
    const fs::path parent = argc > 2 ? fs::path(argv[2]) : fs::temp_directory_path();
    const fs::path fixture = fs::absolute(parent / (L"pulse-git-pack-" + std::to_wstring(GetCurrentProcessId()) +
                                                   L"-" + std::to_wstring(GetTickCount64())));
    if (!fs::create_directory(fixture) || !SetEnvironmentVariableW(L"LOCALAPPDATA", fixture.c_str())) return 2;
    const std::wstring expected_root = fixture.wstring() + L"\\Pulse\\packs";
    if (packs::PacksRoot() != expected_root) return 2;
    const auto& release = GitPackRelease();
    if (release.file_count != 1 || !release.files || !release.files[0].download_name) return 2;
    const auto& file = release.files[0];
    const fs::path key_root = fs::path(expected_root) / release.key;
    const fs::path manifest = key_root / L"installed.json";
    const fs::path library = key_root / release.version / file.name;
    check(fs::is_regular_file(bin / file.name), "DLL sibling exists for no-fallback test");
    check(QueryGitPackState() == GitPackState::Missing && !RunGit(fixture.wstring(), L"--version", 3000, true).started,
          "a sibling DLL does not enable Git without the installed pack");
    // A worktree marker is a file. The very same folder must only become
    // discoverable when the real enhancement pack has been installed.
    const auto worktree = fixture / L"worktree";
    const auto child = worktree / L"folder";
    fs::create_directories(child);
    std::ofstream(worktree / L".git") << "gitdir: ../repository/.git\n";
    const auto status_unavailable = [&] {
        GitRepoStatus saved;
        saved.root = L"prior root";
        saved.branch = L"prior branch";
        saved.changed = 17;
        return FindGitRoot(child.wstring()).empty() &&
               !ReadGitPackStatus(worktree.wstring(), 3000, saved) &&
               saved.root == L"prior root" && saved.branch == L"prior branch" && saved.changed == 17;
    };
    check(status_unavailable(), "missing pack neither discovers a worktree nor replaces a status snapshot");
    std::ifstream asset(assets / file.download_name, std::ios::binary);
    const std::vector<char> bytes{std::istreambuf_iterator<char>(asset), std::istreambuf_iterator<char>()};
    if (bytes.size() != file.packed_size || bytes.size() > MAXDWORD) return 2;
    const UpdateResponseReader local_asset = [&](std::wstring_view url, uint64_t max,
            const std::atomic<bool>&, const std::function<bool(const void*, DWORD)>& consume,
            UpdateError& category, DWORD& code) {
        if (!url.ends_with(file.download_name)) {
            category = UpdateError::HttpStatus;
            code = 404;
            return false;
        }
        return bytes.size() <= max && consume(bytes.data(), static_cast<DWORD>(bytes.size()));
    };
    DWORD error = 0;
    PackInstallProgress cancelled;
    cancelled.cancelled.store(true);
    check(InstallPack(release, expected_root, cancelled, error, local_asset) == PackInstallOutcome::Cancelled,
          "a cancelled install does not select a package");
    ForgetVerifiedGitPack();
    check(QueryGitPackState() == GitPackState::Missing && !fs::exists(manifest),
          "first cancellation stays Missing, not Damaged");
    PackInstallProgress progress;
    check(InstallPack(release, expected_root, progress, error, local_asset) == PackInstallOutcome::Installed,
          "actual build asset installs through PackInstaller core");
    if (error) std::printf("install error=%lu failure=%u\n", error, progress.failure.load());
    ForgetVerifiedGitPack();
    check(GitPackReady(), "actual installed version and digest are accepted");
    const auto version = RunGit(fixture.wstring(), L"--version", 8000, true);
    check(version.started && version.exit_code == 0 && version.out.starts_with("git version "),
          "host bridge invokes installed Git through the downloaded module");
    const auto repo = fixture / L"repository";
    fs::create_directory(repo);
    const auto init = RunGit(repo.wstring(), L"init -q", 8000, true);
    std::ofstream(repo / L"example.txt") << "fixture\n";
    const auto status = RunGit(repo.wstring(), L"status --porcelain=v2 --branch -z", 8000, true);
    check(init.started && !init.exit_code && status.started && !status.exit_code &&
          status.out.find("? example.txt") != std::string::npos, "Git status works in a disposable repository");
    check(FindGitRoot(child.wstring()) == worktree.wstring(), "discovery accepts a .git file in an ancestor");
    const std::wstring folder_name = L"\u6837\u672c \u76ee\u5f55";
    const auto nested = repo / folder_name;
    fs::create_directory(nested);
    std::ofstream(nested / L"first.txt") << "first\n";
    std::ofstream(nested / L"second.txt") << "second\n";
    check(FindGitRoot(nested.wstring() + L"\\") == repo.wstring(),
          "module discovers the repository root from a Unicode child path");
    GitRepoStatus snapshot;
    check(ReadGitPackStatus(repo.wstring(), 8000, snapshot) && snapshot.root == repo.wstring() &&
          !snapshot.branch.empty() && snapshot.changed == 2 && snapshot.files.contains(L"example.txt") &&
          snapshot.untracked_dirs.contains(folder_name) &&
          GitMarkFor(snapshot, folder_name + L"\\first.txt", false) == ui::GitMark::Added,
          "status callbacks preserve branch, files and a collapsed untracked directory");
    const auto add = RunGit(nested.wstring(), L"add -- first.txt second.txt", 8000, true);
    check(add.started && !add.timed_out && !add.exit_code &&
          ReadGitPackStatus(repo.wstring(), 8000, snapshot) && snapshot.changed == 3 &&
          snapshot.untracked_dirs.empty() && snapshot.files.contains(folder_name + L"\\first.txt") &&
          GitMarkFor(snapshot, folder_name, true) == ui::GitMark::Added &&
          GitDirChangeCount(snapshot, folder_name) == 2,
          "new status replaces the prior projection and aggregates staged files by directory");

    std::shared_ptr<void> first, second;
    check(LocateGitPackLibrary(&first) == library.wstring() && first, "get pinned module lease");
    ForgetVerifiedGitPack();
    check(LocateGitPackLibrary(&second) == library.wstring() && second, "verify during an older lease");
    ForgetVerifiedGitPack();
    second.reset();
    check(!RemoveGitPack(error) && error == ERROR_BUSY && fs::is_regular_file(manifest),
          "oldest outstanding lease prevents removal");
    first.reset();
    check(RemoveGitPack(error) && !GitPackReady() && fs::is_regular_file(repo / L"example.txt"),
          "removal disables Git without altering repository");
    check(status_unavailable(), "removal turns off repository discovery and status immediately");

    PackInstallProgress again;
    check(InstallPack(release, expected_root, again, error, local_asset) == PackInstallOutcome::Installed,
          "reinstall packaged bytes in the isolated profile");
    {
        std::fstream damaged(library, std::ios::in | std::ios::out | std::ios::binary);
        char value = 0;
        damaged.read(&value, 1);
        damaged.seekp(0);
        damaged.put(static_cast<char>(value ^ 1));
        check(damaged.good(), "alter one byte of the disposable package fixture");
    }
    ForgetVerifiedGitPack();
    check(QueryGitPackState() == GitPackState::Damaged &&
          !RunGit(repo.wstring(), L"status", 3000, true).started,
          "equal-length damaged package is never loaded");
    check(status_unavailable(), "damaged pack cannot answer repository discovery or status");
    if (!WriteUtf8FileAtomic(manifest.wstring(), L"{\"version\":\"0.0.1\",\"dir\":\"0.0.1\"}\n")) return 2;
    ForgetVerifiedGitPack();
    check(QueryGitPackState() == GitPackState::Outdated && GitPackInstalledVersion() == L"0.0.1",
          "a different installed version is identified without loading it");
    check(status_unavailable(), "version mismatch cannot answer repository discovery or status");
    std::printf("GIT_PACK_RESULT passed=%u failed=%u\n", passed, failed);
    return failed ? 1 : 0;
}
