#pragma once
#include "../ui/extension_store_view.h"
#include "../common/localization.h"
#include <cstdint>
#include <string_view>
#include <vector>

namespace pulse::app {
namespace store_version_detail {
// "MAJOR.MINOR.PATCH" (1 to 4 dotted numbers, missing ones are 0) with an optional
// "-prerelease" of dot-separated alphanumeric identifiers and an ignored "+build".
struct ParsedVersion {
    uint64_t core[4] = {};
    std::vector<std::wstring_view> pre; // empty: a release
};
inline bool ParseNumber(std::wstring_view text, uint64_t& out) {
    if (text.empty() || text.size() > 9) return false;
    out = 0;
    for (wchar_t c : text) {
        if (c < L'0' || c > L'9') return false;
        out = out * 10 + static_cast<uint64_t>(c - L'0');
    }
    return true;
}
inline bool Parse(std::wstring_view text, ParsedVersion& out) {
    if (const auto plus = text.find(L'+'); plus != std::wstring_view::npos) text = text.substr(0, plus);
    std::wstring_view pre;
    if (const auto dash = text.find(L'-'); dash != std::wstring_view::npos) {
        pre = text.substr(dash + 1);
        text = text.substr(0, dash);
        if (pre.empty()) return false;
    }
    size_t count = 0;
    while (true) {
        const auto dot = text.find(L'.');
        if (count == 4 || !ParseNumber(text.substr(0, dot), out.core[count])) return false;
        ++count;
        if (dot == std::wstring_view::npos) break;
        text = text.substr(dot + 1);
    }
    while (!pre.empty()) {
        const auto dot = pre.find(L'.');
        const auto id = pre.substr(0, dot);
        if (id.empty()) return false;
        for (wchar_t c : id)
            if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z'))) return false;
        out.pre.push_back(id);
        if (dot == std::wstring_view::npos) break;
        pre = pre.substr(dot + 1);
        if (pre.empty()) return false;
    }
    return true;
}
} // namespace store_version_detail

// Orders two package versions the way SemVer does: numbers part by part ("1.0.10" > "1.0.9",
// "1.0" == "1.0.0"), and a prerelease such as a test build "1.0.23-dev.2" below its release
// "1.0.23". Returns false when either is not a version; order is then untouched.
inline bool CompareStoreVersions(std::wstring_view a, std::wstring_view b, int& order) {
    using store_version_detail::ParsedVersion;
    ParsedVersion x, y;
    if (!store_version_detail::Parse(a, x) || !store_version_detail::Parse(b, y)) return false;
    for (size_t i = 0; i < 4; ++i)
        if (x.core[i] != y.core[i]) { order = x.core[i] < y.core[i] ? -1 : 1; return true; }
    if (x.pre.empty() || y.pre.empty()) { order = x.pre.empty() == y.pre.empty() ? 0 : (x.pre.empty() ? 1 : -1); return true; }
    for (size_t i = 0; i < x.pre.size() && i < y.pre.size(); ++i) {
        uint64_t nx = 0, ny = 0;
        const bool dx = store_version_detail::ParseNumber(x.pre[i], nx), dy = store_version_detail::ParseNumber(y.pre[i], ny);
        if (dx && dy) { if (nx != ny) { order = nx < ny ? -1 : 1; return true; } continue; }
        if (dx != dy) { order = dx ? -1 : 1; return true; } // numeric identifiers sort first
        if (const int c = x.pre[i].compare(y.pre[i]); c != 0) { order = c < 0 ? -1 : 1; return true; }
    }
    order = x.pre.size() == y.pre.size() ? 0 : (x.pre.size() < y.pre.size() ? -1 : 1);
    return true;
}

// The installed package's button on its catalog card.
// - A listed revision: 已安装 when it is the newest release, else 更新.
// - An unlisted revision (a local or test build) is decided by the version its signed
//   manifest records (package_version) against the newest release (catalog_version):
//   older or a prerelease of it -> 更新; the same version -> 换成商店版; newer -> 已安装,
//   never a downgrade. Without a recorded version nothing says which is newer, so the
//   card offers 安装商店版 and the button says exactly that.
// action_enabled keeps the caller's availability (online, compatible, not busy) when an action is offered.
inline void ApplyInstalledStoreItem(ui::ExtensionStoreItem& item, bool known_revision,
                                    bool latest_revision, const std::wstring& installed_version,
                                    const std::wstring& package_version = {},
                                    const std::wstring& catalog_version = {}) {
    using Id = l10n::StringId;
    const auto installed = [&] { item.button_label = l10n::Get(Id::Installed); item.action_enabled = false; };
    if (known_revision) {
        if (latest_revision) installed();
        else item.button_label = l10n::Get(Id::StoreUpdateItem);
        return;
    }
    // What is installed is what the card names: a local build shows itself, not the catalog's release.
    item.version = installed_version;
    int order = 0;
    if (package_version.empty() || !CompareStoreVersions(package_version, catalog_version, order)) {
        item.button_label = l10n::Get(Id::StoreInstallStoreBuild);
    } else if (order < 0) {
        item.button_label = l10n::Get(Id::StoreUpdateItem);
    } else if (order == 0) {
        item.button_label = l10n::Get(Id::StoreSwitchToStoreBuild);
    } else {
        installed();
        item.size.clear(); // nothing to download
    }
}
}
