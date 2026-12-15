#include "../index/content_folders.h"
#include "../index/content_task_cache_coverage.h"
#include "../app/live_folder_scope.h"
#include <cstdio>

using namespace pulse::index;

int main() {
    unsigned failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        if (!ok) ++failures;
    };
    ContentIndexConfig live;
    live.shared_scope = true;
    const std::wstring wsl = LR"(\\wsl.localhost\Ubuntu\home\Project)";
    const std::wstring web = LR"(\\docs@SSL@8443\DavWWWRoot\Folder)";
    for (auto path : {wsl, web, std::wstring(LR"(\\docs\DavWWWRoot\Folder)"),
            std::wstring(LR"(\\wsl$\Ubuntu\home\Project)")}) {
        auto canonical = path + L"\\";
        check(content_remote::Normalize(canonical) && canonical == path && FolderAuthorized(live, path),
            "explicit provider folder accepted without I/O");
        auto selected = live;
        selected.shared_scope = false;
        selected.roots.push_back({path});
        const auto previous = live;
        IncludeScopedFolders(live, selected, {});
        check(live.roots.empty(), "no global provider access");
        IncludeScopedFolders(live, selected, path.substr(0, path.find_last_of(L'\\')));
        check(live.roots.empty(), "ancestor search is not an explicit selection");
        auto other = path;
        other.back() = towupper(other.back());
        check(!mounted::PathEqual(other, path) && !config_storage::SameStoredPath(other, path) &&
              !SelectedForQuery(selected.roots.front(), other), "sibling differing by case is outside permission");
        IncludeScopedFolders(live, selected, path + L"\\Sub");
        ContentSearchRequest request;
        request.root = path + L"\\Sub";
        auto roots = ContentTaskRoots(live, request);
        check(roots.size() == 1 && roots.front().ends_with(L"\\Sub") &&
              roots.front() == pulse::app::NormalizeLiveScopeKey(request.root), "preserve case during live walk");
        ContentTaskCacheCoverage coverage(live, request);
        coverage.Load(selected);
        check(coverage.Allows(ContentScopeKey(path + L"\\Sub\\Report.txt"), path) &&
              !coverage.Allows(ContentScopeKey(other + L"\\Sub\\Report.txt"), path), "cached results respect case and scope");
        live = previous;
    }
    for (const wchar_t* raw : {LR"(\\wsl$)", LR"(\\wsl.localhost\Ubuntu)", LR"(\\wsl$\Ubuntu\proc\self)",
            LR"(\\wsl$\Ubuntu\dev)", LR"(\\wsl$\Ubuntu\home\..\root)", LR"(\\docs@SSL@65536\share)",
            LR"(\\docs@SSL@0\share)", LR"(\\docs@http\share)", LR"(\\docs@SSL\IPC$)",
            LR"(\\docs@SSL\pipe\child)", LR"(\\docs@SSL\PIPE$)", LR"(\\.\pipe\pulse)", LR"(\\docs@SSL\share\file:stream)"}) {
        std::wstring path(raw);
        check(!content_remote::Normalize(path) && !FolderAuthorized(live, raw), "invalid provider or special directory rejected");
    }
    check(mounted::PathEqual(LR"(\\SMB\share\Folder)", LR"(\\smb\share\folder)"), "SMB stays case insensitive");
    auto map = [](const wchar_t*, wchar_t* result, DWORD size) -> DWORD {
        constexpr wchar_t target[] = LR"(\Device\Mup\;WebDavRedirector\;Z:0000000001\docs@SSL@8443\DavWWWRoot)";
        if (size < std::size(target)) return 0;
        std::copy_n(target, std::size(target), result);
        return static_cast<DWORD>(std::size(target));
    };
    check(mounted::Resolve(LR"(Z:\Folder)", map) == web && mounted::Resolve(LR"(X:\Folder)", map).empty(),
        "WebDAV drive mapping must match the selected drive");
    check(mounted::Resolve(LR"(Z:\..\outside)", map).empty(), "drive traversal rejected");

    VolumeInfo volume;
    volume.enabled = volume.supported = volume.online = true;
    volume.file_system = L"ReFS";
    volume.mount_point = L"R:\\";
    auto shared = SharedContentScope(live, {volume}, {});
    check(shared.roots.size() == 1 && shared.roots.front().path == L"r:\\", "enabled ReFS participates in shared content scope");
    volume.enabled = false;
    check(SharedContentScope(live, {volume}, {}).roots.empty(), "disabled ReFS remains excluded");
    return failures ? 1 : 0;
}
