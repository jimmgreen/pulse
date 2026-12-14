#pragma once
#include "content_config_storage.h"
#include "content_scope.h"
#include "content_remote.h"

namespace pulse::index {
// The shared scope authorizes search, never unattended body extraction.
// Only explicit subfolders have a durable body cache. The legacy database
// can be removed independently by older installations.
inline std::wstring FolderDatabasePath() {
    auto path = config_storage::DatabasePath();
    if (path.empty()) return {};
    path.resize(path.find_last_of(L'\\') + 1);
    return path + L"folders-v1.sqlite";
}
inline ContentIndexConfig ReadContentFolders(const std::wstring& path = FolderDatabasePath()) {
    ContentIndexConfig config;
    if (!path.empty() && !config_storage::ReadConfigFile(path, config)) return {};
    return config;
}
inline bool FolderAuthorized(const ContentIndexConfig& live, const std::wstring& path) {
    const auto key = ContentScopeKey(path);
    if (content_remote::Unc(path)) return content_remote::ValidShare(path) && !ContentPathExcluded(live, key);
    return key.size() > 3 && key[1] == L':' && key[2] == L'\\' &&
        !ContentPathExcluded(live, key) &&
        (!mounted::DeviceKey(path).empty() || std::any_of(live.roots.begin(), live.roots.end(), [&](const auto& root) {
            return ContentPathUnder(key, ContentScopeKey(root.path));
        }));
}
inline bool OnDemandRoot(const ContentIndexRoot& root) {
    return !root.mount_device.empty() || mounted::ExplicitUnc(root.path);
}
inline bool MountMatches(const ContentIndexRoot& root) {
    if (content_remote::Unc(root.path)) return root.mount_device.empty();
    if (!root.mount_device.empty()) return root.mount_device == mounted::DeviceKey(root.path);
    // A previously local volume may have been replaced by a provider.
    return mounted::Resolve(root.path).empty() && network_share::ResolveSharePath(root.path).empty();
}
inline bool SelectedForQuery(const ContentIndexRoot& root, const std::wstring& scope) {
    return !OnDemandRoot(root) || (!scope.empty() &&
        ContentPathUnder(ContentScopeKey(scope), ContentScopeKey(root.path)) && MountMatches(root));
}
inline ContentIndexConfig SelectedContentFolders(const ContentIndexConfig& live, const ContentIndexConfig& selected) {
    auto result = live;
    result.shared_scope = false;
    result.roots.clear();
    for (const auto& folder : selected.roots) {
        const auto key = ContentScopeKey(folder.path);
        // Keep a disconnected selection editable. Its original binding
        // remains mandatory for a query, scan or watch.
        if (!folder.mount_device.empty()) {
            if (ContentPathExcluded(live, key)) continue;
        } else if (!FolderAuthorized(live, folder.path) || !MountMatches(folder)) continue;
        const auto owner = std::find_if(live.roots.begin(), live.roots.end(), [&](const auto& root) {
            return ContentPathUnder(key, ContentScopeKey(root.path));
        });
        result.roots.push_back({folder.path, owner == live.roots.end() ? live.default_encoding : owner->encoding,
                                folder.mount_device});
    }
    return result;
}
// Keep the shared volume configuration local. A filename shard never
// authorizes reading bodies. Only the user's explicit selections do.
inline void IncludeNetworkFolders(ContentIndexConfig& live, const ContentIndexConfig& selected) {
    for (const auto& folder : selected.roots) {
        if ((content_remote::Unc(folder.path) || !folder.mount_device.empty()) && FolderAuthorized(live, folder.path))
            live.roots.push_back({folder.path, live.default_encoding, folder.mount_device});
    }
}
inline void IncludeScopedFolders(ContentIndexConfig& live, ContentIndexConfig selected, const std::wstring& scope) {
    std::erase_if(selected.roots, [&](const auto& root) { return !SelectedForQuery(root, scope); });
    IncludeNetworkFolders(live, selected);
}
} // namespace pulse::index
