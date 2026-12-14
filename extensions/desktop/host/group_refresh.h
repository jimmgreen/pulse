#pragma once
#include "host/directory_refresh.h"
#include <cwctype>
#include <cmath>
#include <unordered_set>

namespace pulse::desktop::refresh {
inline std::wstring Key(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    for (auto& c : p) c = static_cast<wchar_t>(std::towlower(c));
    return p;
}

inline std::wstring Leaf(const std::wstring& path) {
    auto end = path.find_last_not_of(L"\\/");
    if (end == std::wstring::npos) return {};
    auto begin = path.find_last_of(L"\\/", end) + 1;
    return path.substr(begin, end + 1 - begin);
}

struct Changes {
    bool changed = false, relink = false, desktop = false;
    std::unordered_set<std::string> groups;
};

class GroupRefresh {
    struct Bound {
        std::wstring key;
        std::optional<FolderIdentity> identity;
    };
    std::unordered_map<std::string, Bound> bindings_;
    std::unordered_map<std::wstring, std::pair<std::wstring, uint32_t>> tags_;

    void Remember(const model::DesktopItem& item, const std::wstring& renamed_root = {}) {
        if (!item.tag_argb && item.tag_id.empty()) return;
        const auto path = renamed_root.empty() ? item.path : renamed_root + L"\\" + Leaf(item.path);
        tags_[Key(path)] = {item.tag_id, item.tag_argb};
    }

    void Restore(model::DesktopItem& item) {
        if (tags_.empty()) return;
        auto it = tags_.find(Key(item.path));
        if (it != tags_.end()) {
            item.tag_id = std::move(it->second.first);
            item.tag_argb = it->second.second;
            tags_.erase(it);
        }
    }

public:
    DirectoryRefresh worker;

    void Scan(model::DesktopGroup& g, HWND window, UINT message, bool probe = false) {
        if (g.mapped_folder_path.empty()) return;
        auto& binding = bindings_[g.id];
        const auto key = Key(g.mapped_folder_path);
        if (binding.key != key) {
            binding = {key, {}};
            g.mapped_folder_loading = true;
            g.mapped_folder_missing = false;
            g.mapped_folder_read_failed = false;
            probe = false;
        }
        worker.Queue({g.id, g.mapped_folder_path, binding.identity, probe,
                      g.mapped_folder_missing || g.mapped_folder_read_failed}, window, message);
    }

    void Notify(model::DesktopModelState& state, const std::vector<std::wstring>& changed,
                HWND window, UINT message) {
        std::unordered_set<std::wstring> paths;
        for (const auto& dir : changed) paths.insert(Key(dir));
        for (auto& g : state.groups) {
            if (!g.mapped_folder_path.empty() && paths.erase(Key(g.mapped_folder_path))) Scan(g, window, message);
        }
        if (!paths.empty() || changed.empty()) worker.Queue({}, window, message);
    }

    // Explicit file operations need the new desktop membership before the caller can
    // apply its selection or pin. Keep all unaffected mapped items alive meanwhile.
    void Desktop(model::DesktopModelState& state, std::vector<model::DesktopItem> fresh, float scale) {
        std::unordered_map<std::wstring, const model::DesktopItem*> old;
        std::unordered_map<std::string, std::wstring> roots;
        std::unordered_set<std::wstring> hidden;
        for (const auto& g : state.groups) {
            if (g.mapped_folder_path.empty()) continue;
            roots.emplace(g.id, Key(g.mapped_folder_path));
            hidden.insert(roots.at(g.id));
        }
        std::erase_if(bindings_, [&](const auto& entry) {
            const auto it = roots.find(entry.first);
            if (it != roots.end() && it->second == entry.second.key) return false;
            worker.Cancel(entry.first);
            return true;
        });
        for (const auto& it : state.items) {
            if (!it.mapped_owner_group_id.empty()) continue;
            old.emplace(Key(it.path), &it);
            Remember(it);
        }
        for (auto& it : fresh) {
            const auto key = Key(it.path);
            it.hidden_by_mapped_group = it.is_folder && hidden.contains(key);
            if (scale > 0.0f) {
                it.loose_pos.x = static_cast<int>(std::lround(it.loose_pos.x / scale));
                it.loose_pos.y = static_cast<int>(std::lround(it.loose_pos.y / scale));
            }
            if (auto found = old.find(key); found != old.end()) {
                it.pinned_group_id = found->second->pinned_group_id;
                it.force_loose = found->second->force_loose;
                it.loose_pos = found->second->loose_pos;
                it.manual_loose_pos = found->second->manual_loose_pos;
            }
            Restore(it);
        }
        for (auto& item : state.items) {
            if (item.mapped_owner_group_id.empty()) continue;
            const auto root = roots.find(item.mapped_owner_group_id);
            if (root == roots.end()) continue;
            const auto cut = item.path.find_last_of(L"\\/");
            if (cut == std::wstring::npos || Key(item.path.substr(0, cut <= 2 ? cut + 1 : cut)) != root->second) continue;
            fresh.push_back(std::move(item));
        }
        state.items.swap(fresh);
    }

    Changes Apply(model::DesktopModelState& state, std::vector<Result> results) {
        Changes delta;
        for (auto& result : results) {
            if (result.request.group.empty()) {
                if (!result.error) {
                    Desktop(state, std::move(result.items), 0.f);
                    delta.desktop = delta.changed = true;
                }
                continue;
            }
            auto at = std::find_if(state.groups.begin(), state.groups.end(),
                [&](const auto& g) { return Accepts(g, result.request); });
            if (at == state.groups.end()) continue;
            auto& g = *at;
            const bool missing = result.error == ERROR_PATH_NOT_FOUND || result.error == ERROR_FILE_NOT_FOUND ||
                                 result.error == ERROR_BAD_NETPATH || result.error == ERROR_NOT_READY;
            const bool failed = result.error && !missing;
            auto& bound = bindings_[g.id];
            if (result.identity) bound.identity = result.identity;
            const bool renamed = !result.renamed.empty();
            if (renamed) {
                if (g.title == Leaf(g.mapped_folder_path)) g.title = Leaf(result.renamed);
                bound.key = Key(result.renamed);
                g.mapped_folder_path = std::move(result.renamed);
                delta.relink = true;
            }
            if (g.mapped_folder_missing != missing || g.mapped_folder_read_failed != failed) delta.relink = true;
            else if (result.error && !g.mapped_folder_loading) continue;
            g.mapped_folder_missing = missing;
            g.mapped_folder_read_failed = failed;
            g.mapped_folder_loading = false;
            delta.changed = true;
            delta.groups.insert(g.id);
            std::erase_if(state.items, [&](const model::DesktopItem& it) {
                if (it.mapped_owner_group_id != g.id) return false;
                if (renamed) Remember(it, g.mapped_folder_path);
                else Remember(it);
                return true;
            });
            for (auto& it : result.items) {
                Restore(it);
                state.items.push_back(std::move(it));
            }
        }
        if (delta.relink) {
            std::unordered_set<std::wstring> hidden;
            for (const auto& g : state.groups) if (!g.mapped_folder_path.empty()) hidden.insert(Key(g.mapped_folder_path));
            for (auto& it : state.items) if (it.is_folder && it.mapped_owner_group_id.empty())
                it.hidden_by_mapped_group = hidden.contains(Key(it.path));
        }
        return delta;
    }
};

} // namespace pulse::desktop::refresh
