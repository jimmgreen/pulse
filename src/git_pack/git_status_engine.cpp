#include "../app/git_status.h"
#include "../common/git_status_abi.h"
#include "../common/path_utils.h"

#include <algorithm>

namespace pulse::app {
namespace {

using ui::GitMark;

std::wstring FindRepository(std::wstring_view input) {
    std::wstring folder = path::StripExtendedPathPrefix(input);
    std::replace(folder.begin(), folder.end(), L'/', L'\\');
    // Never probe relative paths or climb above the drive/share root.
    size_t base = 3;
    if (folder.starts_with(L"\\\\")) {
        if (folder.starts_with(L"\\\\?\\") || folder.starts_with(L"\\\\.\\")) return {};
        const auto server = folder.find(L'\\', 2);
        if (server == std::wstring::npos || server == 2 || server + 1 >= folder.size()) return {};
        const auto share = folder.find(L'\\', server + 1);
        if (share == server + 1) return {};
        base = share == std::wstring::npos ? folder.size() : share;
    } else if (folder.size() < 3 || folder[1] != L':' || folder[2] != L'\\') {
        return {};
    }
    while (folder.size() > base && folder.back() == L'\\') folder.pop_back();
    for (int depth = 0; depth < 12; ++depth) {
        // Worktrees and submodules use a .git file instead of a directory.
        const auto marker = folder + (folder.back() == L'\\' ? L".git" : L"\\.git");
        if (path::Exists(path::ExtendForApi(marker))) return folder;
        if (folder.size() <= base) break;
        const auto slash = folder.rfind(L'\\');
        if (slash == std::wstring::npos) break;
        folder.resize((std::max)(slash, base));
    }
    return {};
}

GitMark MarkXY(char x, char y) {
    if (x == 'U' || y == 'U') return GitMark::Conflict;
    if (x == 'D' || y == 'D') return GitMark::Deleted;
    if (x == 'A') return GitMark::Added;
    if (x == 'R' || x == 'C') return GitMark::Renamed;
    if (x == 'M' || y == 'M' || x == 'T' || y == 'T') return GitMark::Modified;
    return GitMark::None;
}

// The text after the first `skip` spaces (the path field of a status record).
std::string_view AfterFields(std::string_view rec, int skip) {
    size_t at = 0;
    for (int i = 0; i < skip; ++i) {
        at = rec.find(' ', at);
        if (at == std::string_view::npos) return {};
        ++at;
    }
    return rec.substr(at);
}

int ParseCount(std::string_view text) {
    int n = 0;
    for (char c : text) {
        if (c < '0' || c > '9') break;
        n = n * 10 + (c - '0');
        if (n > 1000000) break;
    }
    return n;
}

} // namespace

bool ParseGitStatusV2(std::string_view out, GitRepoStatus& st) {
    bool header = false;
    size_t pos = 0;
    auto next = [&](std::string_view& rec) {
        if (pos >= out.size()) return false;
        size_t end = out.find('\0', pos);
        if (end == std::string_view::npos) end = out.size();
        rec = out.substr(pos, end - pos);
        pos = end + 1;
        return true;
    };
    std::string_view rec;
    while (next(rec)) {
        if (rec.empty()) continue;
        if (rec[0] == '#') {
            header = true;
            auto value = [&](std::string_view key, std::string_view& v) {
                if (!rec.starts_with(key)) return false;
                v = rec.substr(key.size());
                return true;
            };
            std::string_view v;
            if (value("# branch.oid ", v)) {
                if (v != "(initial)") st.head = GitUtf8ToWide(v.substr(0, 7));
            } else if (value("# branch.head ", v)) {
                if (v != "(detached)") st.branch = GitUtf8ToWide(v);
            } else if (value("# branch.upstream ", v)) {
                st.upstream = GitUtf8ToWide(v);
            } else if (value("# branch.ab ", v)) {
                const size_t plus = v.find('+'), minus = v.find('-');
                if (plus != std::string_view::npos) st.ahead = ParseCount(v.substr(plus + 1));
                if (minus != std::string_view::npos) st.behind = ParseCount(v.substr(minus + 1));
            }
            continue;
        }
        GitMark mark = GitMark::None;
        std::string_view path;
        bool untracked_dir = false;
        const char type = rec[0];
        if (type == '1' && rec.size() > 4) {
            mark = MarkXY(rec[2], rec[3]);
            path = AfterFields(rec, 8);
        } else if (type == '2' && rec.size() > 4) {
            mark = rec[2] == 'C' ? GitMark::Added : GitMark::Renamed;
            path = AfterFields(rec, 9);
            std::string_view original;
            next(original);  // -z puts the source path in its own record
        } else if (type == 'u') {
            mark = GitMark::Conflict;
            path = AfterFields(rec, 10);
        } else if (type == '?' && rec.size() > 2) {
            mark = GitMark::Added;
            path = rec.substr(2);
            if (path.ends_with('/')) untracked_dir = true;
        } else {
            continue;  // '!' (ignored) and anything newer
        }
        if (path.empty() || mark == GitMark::None) continue;
        std::wstring rel = GitLowerPath(GitUtf8ToWide(path));
        if (rel.empty()) continue;
        ++st.changed;
        if (untracked_dir) {
            st.untracked_dirs.insert(rel);
            st.dirs[rel] = StrongerGitMark(st.dirs[rel], GitMark::Added);
            ++st.dir_counts[rel];
        } else {
            st.files[rel] = mark;
        }
        // A folder reads as changed when anything under it is; a deleted or
        // renamed child leaves it modified.
        const GitMark up = mark == GitMark::Deleted || mark == GitMark::Renamed ? GitMark::Modified : mark;
        for (size_t slash = rel.rfind(L'\\'); slash != std::wstring::npos; slash = rel.rfind(L'\\')) {
            rel.resize(slash);
            GitMark& dir = st.dirs[rel];
            dir = StrongerGitMark(dir, up);
            ++st.dir_counts[rel];
        }
    }
    return header;
}

} // namespace pulse::app

namespace pulse::git_pack {

#ifdef PULSE_GIT_RUNNER_TEST_ONLY
#define PULSE_GIT_STATUS_EXPORT
#else
#define PULSE_GIT_STATUS_EXPORT __declspec(dllexport)
#if defined(_M_IX86)
#pragma comment(linker, "/EXPORT:PulseGitReadStatusV1=_PulseGitReadStatusV1@4")
#pragma comment(linker, "/EXPORT:PulseGitFindRootV1=_PulseGitFindRootV1@4")
#endif
#endif

extern "C" PULSE_GIT_STATUS_EXPORT BOOL WINAPI PulseGitFindRootV1(const RootRequestV1* request) noexcept {
    if (!request || request->size != sizeof(*request) || !request->directory || !request->found) return FALSE;
    try {
        const auto root = app::FindRepository(request->directory);
        return !root.empty() && request->found(request->context, root.c_str());
    } catch (...) {
        return FALSE;
    }
}

extern "C" PULSE_GIT_STATUS_EXPORT BOOL WINAPI PulseGitReadStatusV1(const StatusRequestV1* request) noexcept {
    if (!request || request->size != sizeof(*request) || !request->root || !*request->root ||
        !request->header || !request->entry) return FALSE;
    try {
        app::GitRepoStatus status;
        {
            // Reading status must not refresh .git/index and wake the folder watcher.
            const auto run = app::RunGit(request->root,
                L"--no-optional-locks status --porcelain=v2 --branch -z --untracked-files=normal",
                request->timeout_ms, false);
            if (!run.started || run.timed_out || run.exit_code || !app::ParseGitStatusV2(run.out, status)) return FALSE;
        }
        const StatusHeaderV1 header{sizeof(StatusHeaderV1), status.branch.c_str(), status.head.c_str(),
                                    status.upstream.c_str(), status.ahead, status.behind, status.changed,
                                    status.files.size(), status.dirs.size()};
        if (!request->header(request->context, &header)) return FALSE;
        // Release transferred rows as we go instead of keeping two large
        // working-tree snapshots live at the same time.
        while (!status.files.empty()) {
            auto file = status.files.extract(status.files.begin());
            if (!request->entry(request->context, file.key().c_str(), static_cast<BYTE>(file.mapped()), 0, FALSE))
                return FALSE;
        }
        while (!status.dirs.empty()) {
            auto dir = status.dirs.extract(status.dirs.begin());
            const auto count = status.dir_counts.extract(dir.key());
            if (count.empty() || !request->entry(request->context, dir.key().c_str(), static_cast<BYTE>(dir.mapped()),
                                                  count.mapped(), status.untracked_dirs.contains(dir.key()))) return FALSE;
        }
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}

} // namespace pulse::git_pack
