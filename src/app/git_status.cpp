#include "git_status.h"

#include <algorithm>

namespace pulse::app {
namespace {

using ui::GitMark;

int Rank(GitMark mark) {
    switch (mark) {
    case GitMark::Locked: return 1;   // SVN: weaker than any change
    case GitMark::Added: return 2;
    case GitMark::Renamed: return 3;
    case GitMark::Modified:
    case GitMark::Deleted: return 4;
    case GitMark::Conflict: return 5;
    default: return 0;
    }
}

struct Cache {
    std::unordered_map<std::wstring, std::shared_ptr<const GitRepoStatus>> by_root;
    uint64_t revision = 0;
};
Cache& TheCache() {
    static Cache cache;
    return cache;
}

}  // namespace

GitMark StrongerGitMark(GitMark a, GitMark b) { return Rank(b) > Rank(a) ? b : a; }

std::wstring GitLowerPath(std::wstring path) {
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (!path.empty() && path.back() == L'\\') path.pop_back();
    if (!path.empty()) {
        const int src_len = static_cast<int>(path.size());
        const int dst_len = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, path.data(), src_len,
                                          nullptr, 0, nullptr, nullptr, 0);
        if (dst_len > 0) {
            std::wstring lower(static_cast<size_t>(dst_len), L'\0');
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, path.data(), src_len,
                              lower.data(), dst_len, nullptr, nullptr, 0) > 0) {
                return lower;
            }
        }
    }
    return path;
}

std::wstring GitUtf8ToWide(std::string_view text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>((std::max)(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

GitMark GitMarkFor(const GitRepoStatus& st, const std::wstring& rel, bool is_dir) {
    if (is_dir) {
        if (const auto it = st.dirs.find(rel); it != st.dirs.end()) return it->second;
    }
    if (const auto it = st.files.find(rel); it != st.files.end()) return it->second;  // files, submodules
    if (!st.untracked_dirs.empty()) {
        std::wstring up = rel;
        for (size_t slash = up.rfind(L'\\'); slash != std::wstring::npos; slash = up.rfind(L'\\')) {
            up.resize(slash);
            if (st.untracked_dirs.contains(up)) return GitMark::Added;
        }
    }
    return GitMark::None;
}

int GitDirChangeCount(const GitRepoStatus& st, const std::wstring& rel) {
    if (const auto it = st.dir_counts.find(rel); it != st.dir_counts.end()) return it->second;
    if (!st.untracked_dirs.empty()) {
        std::wstring up = rel;
        if (st.untracked_dirs.contains(up)) return 1;
        for (size_t slash = up.rfind(L'\\'); slash != std::wstring::npos; slash = up.rfind(L'\\')) {
            up.resize(slash);
            if (st.untracked_dirs.contains(up)) return 1;
        }
    }
    return 0;
}

std::wstring GitBranchLabel(const GitRepoStatus& st) {
    std::wstring label = !st.branch.empty() ? st.branch : !st.head.empty() ? st.head : std::wstring(L"HEAD");
    if (st.ahead > 0) label += L" \u2191" + std::to_wstring(st.ahead);
    if (st.behind > 0) label += L" \u2193" + std::to_wstring(st.behind);
    return label;
}

std::wstring GitBadgeText(const GitRepoStatus& st) {
    std::wstring label = !st.branch.empty() ? st.branch : !st.head.empty() ? st.head : std::wstring(L"HEAD");
    if (label.size() > 18) label = label.substr(0, 17) + L"\u2026";
    if (st.ahead > 0) label += L" \u2191" + std::to_wstring(st.ahead);
    if (st.behind > 0) label += L" \u2193" + std::to_wstring(st.behind);
    return label;
}

std::shared_ptr<const GitRepoStatus> GitStatusFor(const std::wstring& root) {
    if (root.empty()) return nullptr;
    const auto& map = TheCache().by_root;
    const auto it = map.find(GitLowerPath(root));
    return it == map.end() ? nullptr : it->second;
}

void StoreGitStatus(std::shared_ptr<const GitRepoStatus> status) {
    if (!status) return;
    Cache& cache = TheCache();
    cache.by_root[GitLowerPath(status->root)] = std::move(status);
    ++cache.revision;
}

void ClearGitStatusCache() {
    Cache& cache = TheCache();
    cache.by_root.clear();
    ++cache.revision;
}

uint64_t GitStatusRevision() { return TheCache().revision; }

}  // namespace pulse::app
