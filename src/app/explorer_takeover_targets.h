#pragma once
#include <shlobj.h>
#include "../common/path_utils.h"

namespace pulse::app {

// Virtual shell folders must match the root PIDL itself, never a descendant.
inline bool ExplorerNamespaceFolder(PCIDLIST_ABSOLUTE pidl, std::wstring& folder) {
    const auto matches = [pidl](REFKNOWNFOLDERID id) {
        PIDLIST_ABSOLUTE root = nullptr;
        if (FAILED(SHGetKnownFolderIDList(id, 0, nullptr, &root))) return false;
        const bool same = ILIsEqual(pidl, root) != FALSE;
        CoTaskMemFree(root);
        return same;
    };
    if (matches(FOLDERID_ComputerFolder)) { folder.clear(); return true; }
    if (matches(FOLDERID_RecycleBinFolder)) { folder = L"pulse:recycle"; return true; }
    return false;
}

inline bool ExplorerNamespaceSelection(const std::wstring& folder) {
    return folder.empty() || folder == L"pulse:recycle";
}

// Two recycled items can have exactly the same original name and path.
inline std::wstring ExplorerNamespaceItemKey(const std::wstring& path) {
    return path::FoldedKey(path::StripExtendedPathPrefix(path));
}

constexpr ULONGLONG ExplorerVeilBudgetMs(bool identified) {
    return identified ? 2500 : 250;
}

} // namespace pulse::app
