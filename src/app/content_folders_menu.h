#pragma once
#include "app_internal.h"
#include "content_pack_ui.h"
#include "../index/content_folders.h"
#include "../common/localization.h"

namespace pulse::app {
// Both menus keep a snapshot of the paths displayed. A late status update
// must never turn the user's removal into a different folder's removal.
class ContentFoldersMenu {
    using Id = l10n::StringId;
    static constexpr int add = 501, current = 502, remove = 510;
    index::ContentIndexConfig folders_;
    std::wstring here_;
    static ui::FluentMenuItem Action(int command, Id id) {
        ui::FluentMenuItem item;
        item.command = command;
        item.text = l10n::Get(id);
        return item;
    }
public:
    explicit ContentFoldersMenu(AppState& s) : folders_(s.contentSearch.GetContentFolders()) {}
    void Append(AppState& s, std::vector<ui::FluentMenuItem>& items, const std::wstring& here = {}) {
        const auto config = s.contentSearch.GetConfig();
        if (!s.contentSearch.InstantMode() || !s.contentSearch.ConfigurationReady()) return;
        if (!items.empty()) items.back().separator_after = true;
        const auto status = s.contentSearch.GetStatus();
        if (status.indexing || status.error) {
            auto info = Action(0, status.error ? Id::ContentIndexPartial : Id::ContentIndexBuilding);
            info.enabled = false;
            items.push_back(std::move(info));
        }
        here_ = here;
        if (index::content_remote::Normalize(here_) && index::FolderAuthorized(config, here_)) {
            const auto key = index::ContentScopeKey(here_);
            const bool covered = std::any_of(folders_.roots.begin(), folders_.roots.end(), [&](const auto& r) {
                return index::ContentPathUnder(key, index::ContentScopeKey(r.path));
            });
            if (!covered && folders_.roots.size() < 32) items.push_back(Action(current, Id::ContentIndexAddCurrent));
        }
        auto choose = Action(add, Id::ContentIndexAdd);
        choose.enabled = folders_.roots.size() < 32;
        items.push_back(std::move(choose));
        if (!folders_.roots.empty()) {
            auto list = Action(0, Id::ContentIndexRemove);
            for (const auto& root : folders_.roots) {
                ui::FluentMenuItem item;
                item.command = remove + static_cast<int>(list.children.size());
                item.text = root.path;
                list.children.push_back(std::move(item));
            }
            items.push_back(std::move(list));
        }
    }
    bool Handle(AppState& s, int command) const {
        auto next = s.contentSearch.GetContentFolders();
        if (command >= remove && static_cast<size_t>(command - remove) < folders_.roots.size()) {
            const auto& path = folders_.roots[command - remove].path;
            if (!std::erase_if(next.roots, [&](const auto& r) { return r.path == path; })) return true;
        } else if (command == current || command == add) {
            auto path = here_;
            if (command == add && !PickFolder(s, path, l10n::Get(Id::ContentIndexAdd).c_str(), L"content-index")) return true;
            if (!index::content_remote::Normalize(path) || !index::FolderAuthorized(s.contentSearch.GetConfig(), path)) {
                s.notification_toast.Show(s.hwnd, l10n::Get(Id::ContentIndexNotCovered), l10n::Get(Id::ContentIndexNotCoveredDesc));
                return true;
            }
            const auto key = index::ContentScopeKey(path);
            if (next.roots.size() >= 32 || std::any_of(next.roots.begin(), next.roots.end(), [&](const auto& r) {
                return index::ContentPathUnder(key, index::ContentScopeKey(r.path));
            })) return true;
            next.roots.push_back({std::move(path)});
        } else return false;
        if (OfferContentPack(s)) s.contentSearch.SetContentFolders(next);
        return true;
    }
};
} // namespace pulse::app
