#pragma once
#include "content_config_storage.h"
#include "content_scope.h"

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
inline ContentIndexConfig ReadContentFolders() {
    ContentIndexConfig config;
    const auto path = FolderDatabasePath();
    if (!path.empty() && !config_storage::ReadConfigFile(path, config)) return {};
    return config;
}
inline bool FolderAuthorized(const ContentIndexConfig& live, const std::wstring& path) {
    const auto key = ContentScopeKey(path);
    return key.size() > 3 && key[1] == L':' && key[2] == L'\\' &&
        !ContentPathExcluded(live, key) &&
        std::any_of(live.roots.begin(), live.roots.end(), [&](const auto& root) {
            return ContentPathUnder(key, ContentScopeKey(root.path));
        });
}
inline ContentIndexConfig SelectedContentFolders(const ContentIndexConfig& live, const ContentIndexConfig& selected) {
    auto result = live;
    result.shared_scope = false;
    result.roots.clear();
    for (const auto& folder : selected.roots) {
        const auto key = ContentScopeKey(folder.path);
        if (!FolderAuthorized(live, key)) continue;
        const auto owner = std::find_if(live.roots.begin(), live.roots.end(), [&](const auto& root) {
            return ContentPathUnder(key, ContentScopeKey(root.path));
        });
        result.roots.push_back({folder.path, owner->encoding});
    }
    return result;
}
} // namespace pulse::index
