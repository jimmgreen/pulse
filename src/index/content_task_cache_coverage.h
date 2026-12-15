#pragma once
#include "content_scope.h"

namespace pulse::index {
// Cache rows belong to the root that produced their decoded text. Neither
// a new live root nor an ancestor with a different decoder authorizes reuse.
class ContentTaskCacheCoverage {
public:
    ContentTaskCacheCoverage(const ContentIndexConfig& live, const ContentSearchRequest& query)
        : query_(query), live_(live.roots), requested_(ContentTaskRoots(live, query)) {
        for (auto& root : live_) root.path = ContentScopeKey(std::move(root.path));
    }

    void Load(const ContentIndexConfig& snapshot) {
        for (const auto& root : snapshot.roots) {
            const auto key = ContentScopeKey(root.path);
            if (std::none_of(requested_.begin(), requested_.end(), [&](const auto& path) {
                    return ContentPathUnder(path, key) || (query_.recursive && ContentPathUnder(key, path));
                })) continue;
            if (std::any_of(live_.begin(), live_.end(), [&](const auto& live) {
                    return live.encoding == root.encoding && live.mount_device == root.mount_device &&
                        (ContentPathUnder(live.path, key) || ContentPathUnder(key, live.path));
                })) indexed_.push_back({root.path, key, root.encoding});
        }
    }
    struct IndexedRoot { std::wstring stored, key; text::Encoding encoding; };
    const auto& Indexed() const { return indexed_; }
    // Limit the DB read to overlapping roots as well. The per-row check
    // remains necessary for nested roots with different encodings.
    std::vector<std::wstring> QueryRoots() const {
        std::vector<std::wstring> result;
        for (const auto& root : indexed_) for (const auto& requested : requested_) {
            const auto* common = ContentPathUnder(requested, root.key) ? &requested :
                ContentPathUnder(root.key, requested) ? &root.key : nullptr;
            if (common && std::find(result.begin(), result.end(), *common) == result.end()) result.push_back(*common);
        }
        return result;
    }
    bool Allows(std::wstring_view key, const IndexedRoot& source) const {
        if (!ContentPathUnder(key, source.key) || (query_.skip_system_locations && ContentSystemPathKey(key))) return false;
        // Mirror the live scanner: the first configured root containing the file wins.
        const auto live = std::find_if(live_.begin(), live_.end(), [&](const auto& r) {
            return ContentPathUnder(key, r.path);
        });
        if (live == live_.end() || live->encoding != source.encoding) return false;
        return std::any_of(requested_.begin(), requested_.end(), [&](const auto& path) {
            if (!ContentPathUnder(key, path)) return false;
            const size_t offset = path.size() + (path.ends_with(L'\\') ? 0 : 1);
            return query_.recursive || key.find(L'\\', offset) == key.npos;
        });
    }
    bool Allows(std::wstring_view key, const std::wstring& db_root) const {
        const auto it = std::find_if(indexed_.begin(), indexed_.end(), [&](const auto& r) {
            return r.stored == db_root;
        });
        return it != indexed_.end() && Allows(key, *it);
    }
private:
    const ContentSearchRequest& query_;
    std::vector<ContentIndexRoot> live_;
    std::vector<std::wstring> requested_;
    std::vector<IndexedRoot> indexed_;
};
}
