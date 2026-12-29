#include "context_menu_controller.h"
#include "ctx_session_lease.h"
#include "menu_usage.h"
#include "../common/context_diagnostics.h"
#include "../common/localization.h"

#include "../ipc/ctx_menu_util.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <iterator>
#include <unordered_set>
#include <windows.h>

namespace pulse::app {

namespace {

// The submenu each row sits in: children follow their parent row.
std::vector<std::wstring> ParentKeys(const std::vector<ops::ShellMenuItem>& items) {
    std::vector<std::wstring> parents(items.size());
    std::vector<std::wstring> path;
    for (size_t i = 0; i < items.size(); ++i) {
        const size_t depth = items[i].depth ? items[i].depth : items[i].child ? 1 : 0;
        if (depth < path.size()) path.resize(depth);
        if (!path.empty()) parents[i] = path.back();
        path.push_back(parents[i] + items[i].clsid + L'\x1F' + items[i].text + L'\x1E');
    }
    return parents;
}

// A cached row and a live row are the same command: same handler, same
// submenu, and the same verb (or, without one, the same label).
bool SameComCommand(const ops::ShellMenuItem& cached, const ops::ShellMenuItem& live) {
    if (cached.child != live.child || cached.depth != live.depth || cached.has_children != live.has_children ||
        cached.clsid != live.clsid)
        return false;
    if (!cached.verb.empty() || !live.verb.empty()) return cached.verb == live.verb;
    return cached.text == live.text;
}

// Cached IDs are synthetic. Only one enabled command in the same handler and
// submenu can consume a click. Never ask the host to guess by label or verb.
uint32_t ArchiveRoute(const std::vector<ops::ShellMenuItem>& items,
                      const ops::ShellMenuItem& leaf, const std::wstring& parent) {
    const auto parents = ParentKeys(items);
    uint32_t found = 0;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        if (!item.id || (item.id >= ContextMenuController::kPredictedIdFirst &&
                         item.id <= ContextMenuController::kPredictedIdLast)) continue;
        if (parents[i] != parent || !SameComCommand(leaf, item) || leaf.text != item.text ||
            (leaf.clsid.empty() && leaf.handler != item.handler)) continue;
        if (found || !item.enabled) return 0;
        found = item.id;
    }
    return found;
}

// A partial answer laid over rows painted from the cache: matched rows take
// the live row (its host id, label, state), the others stay as painted, and
// live rows the cache did not have wait for the complete answer.
std::vector<ops::ShellMenuItem> OverlayLiveRows(std::vector<ops::ShellMenuItem> predicted,
                                                const std::vector<ops::ShellMenuItem>& live) {
    const auto predicted_parents = ParentKeys(predicted);
    const auto live_parents = ParentKeys(live);
    std::vector<bool> used(live.size(), false);
    for (size_t i = 0; i < predicted.size(); ++i) {
        for (size_t j = 0; j < live.size(); ++j) {
            if (used[j] || live_parents[j] != predicted_parents[i] ||
                !SameComCommand(predicted[i], live[j]))
                continue;
            used[j] = true;
            predicted[i] = live[j];
            break;
        }
    }
    return predicted;
}

// Shell replies decode new buffers even when the software icon is unchanged.
// Reuse pixels only, never IDs/state: the renderer can retain its device bitmap.
// Position is just a cheap candidate lookup; exact pixel equality makes reuse
// valid even when a provider reorders rows. Changed/removed icons stay changed.
void ReuseIconPixels(common::MenuIconRef& fresh, const common::MenuIconRef& previous) {
    if (fresh != previous && fresh && previous && fresh->Valid() && previous->Valid() &&
        fresh->width == previous->width && fresh->height == previous->height &&
        fresh->bgra == previous->bgra)
        fresh = previous;
}

void ReuseComIcons(std::vector<ops::ShellMenuItem>& fresh,
                   const std::vector<ops::ShellMenuItem>& previous) {
    for (size_t i = 0, count = (std::min)(fresh.size(), previous.size()); i < count; ++i)
        ReuseIconPixels(fresh[i].icon, previous[i].icon);
}

void ReuseStaticIcons(std::vector<StaticVerb>& fresh, const std::vector<StaticVerb>& previous) {
    for (size_t i = 0, count = (std::min)(fresh.size(), previous.size()); i < count; ++i) {
        ReuseIconPixels(fresh[i].icon_pixels, previous[i].icon_pixels);
        ReuseStaticIcons(fresh[i].children, previous[i].children);
    }
}

bool SameStaticVerbs(const std::vector<StaticVerb>& a, const std::vector<StaticVerb>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        // Icons resolve on the live pass only (seeded rows have none), so a
        // row that just got its icon counts as changed and repaints.
        if (a[i].verb != b[i].verb || a[i].display != b[i].display ||
            a[i].app_path != b[i].app_path || a[i].command != b[i].command ||
            a[i].mnemonic != b[i].mnemonic || a[i].icon_pixels != b[i].icon_pixels ||
            a[i].delegate_clsid != b[i].delegate_clsid ||
            a[i].drop_target_clsid != b[i].drop_target_clsid ||
            a[i].reg_key != b[i].reg_key || a[i].reg_root != b[i].reg_root ||
            a[i].multi_select_model != b[i].multi_select_model ||
            a[i].has_dde != b[i].has_dde ||
            !SameStaticVerbs(a[i].children, b[i].children))
            return false;
    }
    return true;
}

// Stored rows against a new answer: host ids differ every session and do not
// count, everything painted does.
bool SameLayoutRows(const std::vector<ops::ShellMenuItem>& a,
                    const std::vector<ops::ShellMenuItem>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if ((a[i].id == 0) != (b[i].id == 0) || a[i].enabled != b[i].enabled ||
            a[i].separator_after != b[i].separator_after ||
            a[i].has_children != b[i].has_children || a[i].child != b[i].child || a[i].depth != b[i].depth ||
            a[i].mnemonic != b[i].mnemonic || a[i].verb != b[i].verb ||
            a[i].text != b[i].text || a[i].clsid != b[i].clsid || a[i].handler != b[i].handler)
            return false;
    }
    return true;
}

// Only check roots: the provider's children share its CLSID and the
// "Choose another app" child can itself have the openas verb.
bool IsOpenWithRow(const ShellMenuEntry& entry) {
    if (ipc::IsOpenWithSubmenuVerb(entry.verb) ||
        _wcsicmp(entry.clsid.c_str(), L"{09799AFB-AD67-11d1-ABCD-00C04FC30936}") == 0) return true;
    // Some snapshots lack the verb. Match only a picker caption, never
    // an application shortcut such as "Open with Paint".
    if (!entry.verb.empty()) return false;
    auto label = ipc::NormalizeCatalogText(entry.text);
    if (label.ends_with(L"...")) label.resize(label.size() - 3);
    else if (label.ends_with(L"…")) label.pop_back();
    return label == L"openwith" || label == L"打开方式" || label == L"打開方式" || label == L"開啟檔案";
}

ShellMenuEntry ComEntry(const ops::ShellMenuItem& item, int command = 0) {
    ShellMenuEntry entry;
    entry.command = command;
    entry.text = item.text;
    entry.mnemonic = item.mnemonic;
    entry.enabled = item.enabled;
    entry.verb = item.verb;
    entry.from_com = true;
    entry.clsid = item.clsid;
    entry.handler = item.handler;
    entry.icon = item.icon;
    return entry;
}

ui::FluentMenuItem ShellDisplayEntry(const ShellMenuEntry& entry) {
    ui::FluentMenuItem row;
    row.command = entry.command;
    row.text = entry.text;
    if (entry.node_configurable) row.placement_key = entry.node_key;
    row.mnemonic = entry.mnemonic;
    row.enabled = entry.enabled;
    row.icon = entry.icon;
    for (const auto& child : entry.children) {
        if (child.text.empty() || (child.command == 0 && child.children.empty())) continue;
        auto converted = ShellDisplayEntry(child);
        if (child.children.empty() || !converted.children.empty()) row.children.push_back(std::move(converted));
    }
    return row;
}

} // namespace

void AppendShellSection(std::vector<ui::FluentMenuItem>& items,
                        const std::vector<ShellMenuEntry>& entries) {
    context_diagnostics::Batch diagnostic(L"append-shell");
    if (entries.empty()) return;
    auto lower = [](std::wstring s) {
        for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
        return s;
    };
    std::unordered_set<std::wstring> seen;
    for (const auto& it : items)
        if (!it.text.empty()) seen.insert(lower(it.text));

    size_t added = 0;
    for (const auto& e : entries) {
        const bool header = !e.children.empty();
        if (e.text.empty() || (e.command == 0 && !header)) { diagnostic.Row(L"drop-invalid", e.text); continue; }
        const std::wstring key = lower(e.text);
        if (!seen.insert(key).second) { diagnostic.Row(L"drop-duplicate-label", e.text); continue; }
        if (added == 0 && !items.empty()) items.back().separator_after = true;
        ui::FluentMenuItem row = ShellDisplayEntry(e);
        // One live slot across picker/flyout transitions. Keep the real
        // node identities for filtering and the individual app commands.
        if (IsOpenWithRow(e)) row.placement_key = L"n:synthetic:open-with";
        if (header && row.children.empty()) continue;
        items.push_back(std::move(row));
        ++added;
    }
}

std::vector<ui::FluentMenuItem> ReconcileCtxDisplay(
    const std::vector<ui::FluentMenuItem>& shown, const std::vector<ui::FluentMenuItem>& fresh,
    CtxReconcileStats* stats, bool append_late) {
    auto lower = [](const std::wstring& text) {
        std::wstring out = text;
        for (auto& c : out) c = static_cast<wchar_t>(std::towlower(c));
        return out;
    };
    std::vector<std::wstring> fresh_keys;
    fresh_keys.reserve(fresh.size());
    for (const auto& row : fresh) fresh_keys.push_back(row.placement_key.empty() ? lower(row.text) : row.placement_key);
    const size_t missing = shown.size();
    std::vector<size_t> shown_at(fresh.size(), missing);
    CtxReconcileStats result;
    std::vector<ui::FluentMenuItem> out = shown;
    for (size_t i = 0; i < out.size(); ++i) {
        const bool separator = shown[i].separator_after;
        const std::wstring key = shown[i].placement_key.empty() ? lower(shown[i].text) : shown[i].placement_key;
        size_t match = fresh.size();
        if (!key.empty()) {
            for (size_t j = 0; j < fresh.size(); ++j) {
                if (shown_at[j] == missing && fresh_keys[j] == key) { match = j; break; }
            }
        }
        if (match < fresh.size()) {
            shown_at[match] = i;
            out[i] = fresh[match];
        } else if (!key.empty() && out[i].command != CmdSettingsContextMenu) {
            // Predicted, but this selection does not have it: keep the place.
            out[i].enabled = false;
            for (auto& child : out[i].children) child.enabled = false;
            ++result.greyed;
        }
        out[i].separator_after = separator;
    }
    // Preserve existing siblings' relative order. Put new commands before
    // the next already-visible row in the canonical display, not after the
    // settings footer. The backward minimum keeps late siblings ordered even
    // if an earlier partial response froze two existing rows in reverse.
    std::vector<size_t> insert_before(fresh.size(), missing);
    // A cold menu may exchange the standalone settings footer for a More
    // submenu with its own Settings. Keep the visible footer as an anchor.
    size_t anchor = !shown.empty() && shown.back().command == CmdSettingsContextMenu ? missing - 1 : missing;
    for (size_t j = fresh.size(); j-- > 0;) {
        if (shown_at[j] != missing) anchor = (std::min)(anchor, shown_at[j]);
        else if (!fresh[j].text.empty()) {
            if (append_late) {
                insert_before[j] = anchor;
                ++result.late;
            } else ++result.withheld;
        }
    }
    if (result.late) {
        std::vector<std::vector<size_t>> slots(out.size() + 1);
        for (size_t j = 0; j < fresh.size(); ++j)
            if (shown_at[j] == missing && !fresh[j].text.empty()) slots[insert_before[j]].push_back(j);
        std::vector<ui::FluentMenuItem> merged;
        merged.reserve(out.size() + result.late);
        for (size_t i = 0; i <= out.size(); ++i) {
            for (size_t j : slots[i]) merged.push_back(fresh[j]);
            if (i < out.size()) merged.push_back(std::move(out[i]));
        }
        out = std::move(merged);
    }
    context_diagnostics::Batch diagnostic(L"reconcile");
    diagnostic.Number(L"greyed", result.greyed);
    diagnostic.Number(L"withheld", result.withheld);
    diagnostic.Number(L"late", result.late);
    for (const auto& row : out) diagnostic.Row(row.enabled ? L"candidate-enabled" : L"candidate-disabled", row.text);
    if (stats) *stats = result;
    return out;
}

namespace {
std::wstring NodePart(const std::wstring& value) {
    return std::to_wstring(value.size()) + L":" + value;
}

void IdentifyMenuNodes(std::vector<ShellMenuEntry>& rows, const std::wstring& parent,
                       const std::wstring& inherited_source, bool inherited_configurable, unsigned depth = 0) {
    std::unordered_map<std::wstring, size_t> counts;
    for (auto& row : rows) {
        if (row.source_identity.empty()) row.source_identity = !row.clsid.empty()
            ? L"com:" + ipc::ToLowerVerb(row.clsid) : !inherited_source.empty()
            ? inherited_source : row.from_com ? L"com:unknown" : L"static:unknown";
        const auto identity = !row.verb.empty() ? L"v:" + ipc::ToLowerVerb(row.verb)
            : L"t:" + ipc::NormalizeCatalogText(row.text);
        const bool compression_parent = parent.empty() && row.source_identity == L"synthetic:compression";
        row.node_key = compression_parent ? L"n:synthetic:compression" :
            L"n:" + NodePart(parent) + NodePart(row.source_identity) +
            NodePart(identity) + (row.children.empty() ? L":v" : L":f");
        ++counts[row.node_key];
    }
    for (auto& row : rows) {
        const bool known_source = row.source_identity != L"com:unknown" && row.source_identity != L"static:unknown" &&
            row.source_identity != L"registry:0:" && row.source_identity != L"registry:1:" && row.source_identity != L"registry:2:";
        row.node_configurable = inherited_configurable && known_source && counts[row.node_key] == 1 && depth <= 16;
        if (depth < 16) IdentifyMenuNodes(row.children, row.node_key, row.source_identity, row.node_configurable, depth + 1);
        else for (auto& child : row.children) child.node_configurable = false;
    }
}

void ApplyNodeChoices(const ContextMenuPrefs& prefs, std::vector<ShellMenuEntry>& rows,
                      const std::unordered_set<std::wstring>& ambiguous,
                      const std::wstring& parent = L"", bool ancestors_configurable = true) {
    const auto configurable = [&](const auto& row) {
        return row.node_configurable && !row.node_key.empty() && !ambiguous.contains(row.node_key);
    };
    std::erase_if(rows, [&](auto& row) {
        row.node_configurable = row.node_configurable && ancestors_configurable;
        if (configurable(row) && !prefs.NodeEnabled(row.node_key)) return true;
        const bool had_children = !row.children.empty();
        ApplyNodeChoices(prefs, row.children, ambiguous, row.node_key, configurable(row));
        return had_children && row.children.empty();
    });
    const auto found = prefs.node_order.find(parent);
    if (found == prefs.node_order.end() || found->second.empty()) return;
    std::unordered_map<std::wstring, size_t> ranks;
    for (size_t i = 0; i < found->second.size(); ++i) ranks.emplace(found->second[i], i);
    const auto rank = [&](const auto& row) {
        const auto at = ranks.find(row.node_key); return at == ranks.end() ? ranks.size() : at->second;
    };
    // Ambiguous occurrences keep their slots; only stable siblings move.
    std::vector<ShellMenuEntry> movable;
    for (const auto& row : rows) if (configurable(row)) movable.push_back(row);
    std::stable_sort(movable.begin(), movable.end(), [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
    size_t next = 0;
    for (auto& row : rows) if (configurable(row)) row = std::move(movable[next++]);
}

void RecordMenuNodes(std::vector<SeenMenuItem>& catalog, const std::vector<ShellMenuEntry>& rows, const std::wstring& parent = L"",
                     const std::wstring& root_key = L"", unsigned depth = 0) {
    if (depth > 16) return;
    uint32_t position = 0;
    for (const auto& row : rows) {
        SeenMenuItem item;
        item.default_order = position++;
        item.key = row.node_key; item.text = row.text; item.flyout = !row.children.empty();
        item.from_com = row.from_com; item.category = ipc::ClassifyExplorerItem(row.verb, row.text, item.flyout);
        item.parent_key = parent; item.source = row.source_identity; item.depth = depth;
        item.configurable = row.node_configurable;
        item.root_key = !root_key.empty() ? root_key : !row.clsid.empty() ? ipc::HandlerCatalogKey(row.clsid)
            : ipc::IsCompressVendorFlyout(row.text) ? ipc::CompressCatalogKey() : ipc::CatalogKey(row.text, item.flyout);
        const auto child_root = item.root_key;
        catalog.push_back(std::move(item));
        RecordMenuNodes(catalog, row.children, row.node_key, child_root, depth + 1);
    }
}
bool HasNodeChoices(const ContextMenuPrefs& prefs) {
    return !prefs.node_order.empty() || std::any_of(prefs.item_enabled.begin(), prefs.item_enabled.end(),
        [](const auto& choice) { return !choice.second && choice.first.starts_with(L"n:"); });
}
} // namespace

static std::vector<ShellMenuEntry> ApplyExplorerPrefsImpl(const ContextMenuPrefs& prefs,
    const std::vector<ShellMenuEntry>& entries, bool identify_nodes) {
    context_diagnostics::Batch diagnostic(L"preferences");
    std::vector<ShellMenuEntry> compress_top;
    struct Ranked {
        ShellMenuEntry entry;
        int rank = 4;
    };
    std::vector<Ranked> kept;
    kept.reserve(entries.size());
    int mru_kept = 0;
    const int mru_cap = prefs.open_with_mru;
    int vendor_index = -1;

    const bool compress_on = prefs.RowEnabled(ipc::CompressCatalogKey(),
        ipc::CtxMenuCategory::Software, true);

    for (const auto& e : entries) {
        diagnostic.Row(e.from_com ? L"input-com" : L"input-static", e.text);
        if (e.text.empty()) { diagnostic.Row(L"drop-empty"); continue; }
        if (!e.clsid.empty() && !prefs.HandlerEnabled(e.clsid)) { diagnostic.Row(L"drop-handler-disabled", e.clsid); continue; }
        const bool flyout = !e.children.empty();
        if (!flyout && ipc::IsCompressTopLevel(e.text)) {
            diagnostic.Row(compress_on ? L"regroup-compression" : L"drop-compression-preference", e.text);
            if (compress_on) compress_top.push_back(e);
            continue;
        }
        const auto cat = ipc::ClassifyExplorerItem(e.verb, e.text, flyout);
        const std::wstring key = !e.clsid.empty()
            ? ipc::HandlerCatalogKey(e.clsid)
            : ipc::CatalogKey(e.text, flyout);
        diagnostic.Number(L"category", static_cast<unsigned>(cat));
        if (!prefs.RowEnabled(key, cat, e.from_com)) {
            diagnostic.Row(prefs.item_enabled.contains(key) ? L"drop-item-override" : L"drop-category-or-com-preference", e.text);
            continue;
        }
        if (cat == ipc::CtxMenuCategory::OpenWith && ipc::IsOpenWithMruText(e.text)) {
            if (mru_cap >= 0 && mru_kept >= mru_cap) { diagnostic.Row(L"drop-mru-cap", e.text); continue; }
            ++mru_kept;
        }
        // Explorer's order: vendor flyouts, then software verbs, 打开方式, 打印,
        // and 发送到 / image / system verbs last. Ranking by category instead of
        // "is a flyout" keeps the 发送到 submenu from jumping above the software
        // section now that the share group defaults to on.
        int rank = 4;
        if (cat == ipc::CtxMenuCategory::Software) rank = flyout ? 0 : 1;
        else if (cat == ipc::CtxMenuCategory::OpenWith) rank = 2;
        else if (cat == ipc::CtxMenuCategory::Print) rank = 3;
        if (flyout && ipc::IsCompressVendorFlyout(e.text))
            vendor_index = static_cast<int>(kept.size());
        kept.push_back({ e, rank });
    }

    auto append_compress_children = [&](ShellMenuEntry& dest) {
        for (auto& row : compress_top) {
            if (dest.children.size() >= static_cast<size_t>(ipc::kMaxSubmenuChildren)) break;
            bool dup = false;
            for (const auto& c : dest.children)
                if (ipc::ToLowerVerb(c.text) == ipc::ToLowerVerb(row.text)) {
                    dup = true;
                    break;
                }
            if (dup) diagnostic.Row(L"drop-compression-duplicate", row.text);
            if (!dup) dest.children.push_back(std::move(row));
        }
        compress_top.clear();
    };

    if (!compress_top.empty() && vendor_index >= 0) {
        append_compress_children(kept[static_cast<size_t>(vendor_index)].entry);
    } else if (!compress_top.empty()) {
        ShellMenuEntry group;
        group.text = l10n::Cn(ipc::CompressFlyoutText());
        group.from_com = true;
        group.source_identity = L"synthetic:compression";
        append_compress_children(group);
        if (!group.children.empty())
            kept.insert(kept.begin(), { std::move(group), 0 });
    }

    std::stable_sort(kept.begin(), kept.end(),
                     [](const Ranked& a, const Ranked& b) { return a.rank < b.rank; });

    // No row cap: a long menu is shortened by hiding rows (管理右键项), never
    // by cutting or folding them into a 「更多」 flyout.
    std::vector<ShellMenuEntry> out;
    out.reserve(kept.size());
    for (auto& row : kept) out.push_back(std::move(row.entry));
    if (identify_nodes) {
        IdentifyMenuNodes(out, L"", L"", true);
        if (HasNodeChoices(prefs)) {
            std::unordered_set<std::wstring> ambiguous;
            for (const auto& row : prefs.seen) if (row.tree_node && !row.configurable) ambiguous.insert(row.key);
            ApplyNodeChoices(prefs, out, ambiguous);
        }
    }
    return out;
}

std::vector<ShellMenuEntry> ApplyExplorerPrefs(const ContextMenuPrefs& prefs,
                                               const std::vector<ShellMenuEntry>& entries) {
    return ApplyExplorerPrefsImpl(prefs, entries, true);
}

std::wstring ContextMenuController::CacheKey(bool background,
                                             const std::wstring& extension, bool multi) {
    if (background) return L":bg";
    std::wstring key = extension.empty() ? L":file" : extension;
    if (multi) key += L"|m";
    return key;
}

void ContextMenuController::StartQuery(
    ContextMenuPrefs& prefs, HWND hwnd,
    std::vector<std::wstring> paths, bool background, std::wstring extension,
    bool extended,
    const std::function<std::wstring(const std::wstring&)>& normalize_path,
    const std::function<void(const std::wstring&)>& prefetch_static) {
    if (paths.empty()) return;
    if (normalize_path) {
        for (auto& path : paths) path = normalize_path(path);
    }
    auto disabled_handlers = prefs.DisabledHandlerClsids();
    std::sort(disabled_handlers.begin(), disabled_handlers.end());
    if (token_ != 0 && query_cache_generation_ == cache_generation_ &&
        CanReuseContextSession(query_started_at_, GetTickCount64()) &&
        background_ == background && paths_ == paths &&
        extended_ == extended && disabled_handlers_ == disabled_handlers) {
        if (prefetch_static) prefetch_static(extension);
        return;
    }
    Close();
    const auto now = GetTickCount64();
    std::erase_if(archive_clicks_, [&](const auto& entry) {
        if (now - entry.second.since <= kDrainMs) return false;
        if (operations_.close) operations_.close(entry.first);
        return true;
    });
    if (draining_.token != 0 && draining_.token != token_ &&
        GetTickCount64() - draining_.since > kDrainMs) {
        if (operations_.close) operations_.close(draining_.token);
        draining_ = {};
    }
    uint32_t token = 0;
    if (operations_.query)
        token = operations_.query(paths, hwnd, background, extended,
                                  disabled_handlers);
    paths_ = std::move(paths);
    background_ = background;
    extended_ = extended;
    disabled_handlers_ = std::move(disabled_handlers);
    extension_ = std::move(extension);
    if (background && extension_.empty()) extension_ = ipc::kBackgroundVerbKey;
    names_ = CtxNamesFor(paths_, background_);
    context_diagnostics::Batch diagnostic(L"start-query");
    diagnostic.Number(L"token", token);
    diagnostic.Number(L"selection-count", paths_.size());
    token_ = token;
    query_cache_generation_ = cache_generation_;
    com_ready_ = false;
    com_predicted_ = false;
    com_items_.clear();
    query_started_at_ = token == 0 ? 0 : GetTickCount64();
    static_verbs_.clear();
    if (const auto found = static_cache_.find(extension_); found != static_cache_.end())
        static_verbs_ = found->second;
    if (token_ != 0) SeedComItemsFromCache();
    if (prefetch_static) prefetch_static(extension_);
}

void ContextMenuController::Close() {
    const uint32_t live = token_;
    const bool drain = live != 0 && !com_ready_ && query_started_at_ != 0;
    Draining next;
    if (drain) {
        next = { live, CacheKey(background_, extension_, paths_.size() > 1), names_,
                 query_cache_generation_, GetTickCount64() };
    }
    display_snapshot_valid_ = false;
    menu_com_items_.clear();
    menu_static_verbs_.clear();
    token_ = 0;
    paths_.clear();
    background_ = false;
    extended_ = false;
    disabled_handlers_.clear();
    com_ready_ = false;
    com_predicted_ = false;
    com_items_.clear();
    static_verbs_.clear();
    extension_.clear();
    names_ = {};
    query_started_at_ = 0;
    if (drain) {
        if (draining_.token != 0 && operations_.close) operations_.close(draining_.token);
        draining_ = std::move(next);
        return;
    }
    if (live && operations_.close) operations_.close(live);
}

void ContextMenuController::WaitUntilReady(
    HWND hwnd, const std::function<void()>& pump_messages, uint32_t timeout_ms) {
    if (!hwnd || token_ == 0 || com_ready_) return;
    if (pump_messages) pump_messages();
    if (com_ready_) return;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (!com_ready_) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;
        MsgWaitForMultipleObjects(0, nullptr, FALSE,
                                  static_cast<DWORD>(deadline - now), QS_ALLINPUT);
        if (pump_messages) pump_messages();
    }
}

namespace {
// Pulse's own 新建 flyout (the toolbar New menu's rows) is in the base menu.
bool HasPulseNewMenu(const std::vector<ui::FluentMenuItem>& base_items) {
    for (const auto& row : base_items) {
        for (const auto& child : row.children) {
            if (child.command == CmdNewMarkdownFile ||
                (child.command >= CmdShellNewBase && child.command < CmdShellNewBase + kMaxShellNewItems))
                return true;
        }
    }
    return false;
}

// Explorer's 新建 submenu (Directory\Background\shellex\ContextMenuHandlers\New).
bool IsNativeNewEntry(const ShellMenuEntry& entry) {
    return _wcsicmp(entry.clsid.c_str(), L"{D969A300-E7FF-11d0-A93B-00A0C90F2719}") == 0;
}
} // namespace

std::vector<ui::FluentMenuItem> ContextMenuController::BuildDisplay(
    ContextMenuPrefs& prefs, const std::vector<ui::FluentMenuItem>& base_items,
    bool& prefs_changed) const {
    context_diagnostics::Batch diagnostic(L"build-display");
    diagnostic.Number(L"token", token_);
    diagnostic.Row(com_predicted_ ? L"cache-predicted" : L"live-layout");
    std::vector<ui::FluentMenuItem> display = base_items;
    auto entries = ComposeEntries(prefs, prefs_changed);
    // The same entries already sit in Pulse's 新建 flyout; one 新建 is enough.
    if (HasPulseNewMenu(base_items)) {
        for (const auto& entry : entries) if (IsNativeNewEntry(entry)) diagnostic.Row(L"drop-native-new-duplicate", entry.text);
        std::erase_if(entries, IsNativeNewEntry);
    }
    // Compose already discovers identities. A default display needs only the
    // legacy filtering/grouping; do not allocate the same node keys twice.
    // Read choices on every build so a new hide/order takes effect immediately.
    const size_t shell_begin = display.size();
    const auto shell_entries = ApplyExplorerPrefsImpl(prefs, entries, HasNodeChoices(prefs));
    AppendShellSection(display, shell_entries);
    std::vector<FoldShellInfo> shell;
    shell.reserve(shell_entries.size());
    for (const auto& entry : shell_entries) {
        FoldShellInfo info;
        info.text = entry.text;
        info.node_key = entry.node_key;
        info.group = ShellRowGroup(entry.verb, entry.clsid, entry.source_identity);
        info.open_with = IsOpenWithRow(entry);
        shell.push_back(std::move(info));
    }
    // Folded menu: the shape follows the placements frozen at the open; the
    // live prefs only change row states. The manage row lands in 「更多」, or
    // last when nothing folds.
    FoldContext fold;
    fold.layout = fold_layout_valid_ ? &fold_layout_ : &prefs;
    fold.live = &prefs;
    fold.surface = background_ ? BuiltinMenuSurface::Background : BuiltinMenuSurface::Item;
    fold.recent = fold_recent_;
    fold.uses = [](const std::wstring& key) { return MenuUsage::Instance().Count(key); };
    fold.pending = !AnswersComplete() || deferred_base_items_pending_;
    display = FoldContextMenu(std::move(display), shell_begin, shell, fold, fold_);
    // A title-based preference is imported only after the fold has found an
    // exact, unambiguous live row for it. Future files need only the stable ID.
    for (size_t slot = 0; slot < fold_.pin_keys.size(); ++slot) {
        const auto& key = fold_.pin_keys[slot];
        const auto& legacy = fold_.pin_legacy_keys[slot];
        if (legacy.empty() || prefs.RowPlacement(key) != MenuPlacement::Default) continue;
        const auto old = prefs.RowPlacement(legacy);
        if (old == MenuPlacement::Default) continue;
        prefs.SetRowPlacement(key, old);
        prefs.SetRowPlacement(legacy, MenuPlacement::Default);
        prefs_changed = true;
    }
    for (const auto& row : display) {
        diagnostic.Row(row.enabled ? L"candidate-enabled" : L"candidate-disabled", row.text);
        for (const auto& child : row.children) diagnostic.Row(child.enabled ? L"candidate-child-enabled" : L"candidate-child-disabled", child.text);
    }
    return display;
}

bool ContextMenuController::AnswersComplete() const {
    const bool com_late = token_ != 0 && !com_ready_;
    const bool static_late = static_pending_.contains(extension_) &&
                             !static_cache_.contains(extension_);
    return !com_late && !static_late;
}

bool ContextMenuController::MayGrowAfterOpen() const {
    if (static_pending_.contains(extension_) && !static_cache_.contains(extension_)) return true;
    if (token_ == 0 || com_ready_) return false;
    if (!com_predicted_) return true;
    const CtxHandlerStats* stats = ComHandlerStats(CacheKey(background_, extension_, paths_.size() > 1));
    if (!stats || stats->empty()) return true;
    return std::any_of(stats->begin(), stats->end(),
                       [](const CtxHandlerStat& stat) { return !stat.done; });
}

std::vector<ui::FluentMenuItem> ContextMenuController::BuildOpenDisplay(
    ContextMenuPrefs& prefs, const std::vector<ui::FluentMenuItem>& base_items,
    bool& prefs_changed) {
    fold_layout_ = ContextMenuPrefs{};
    fold_layout_.persist = false;
    fold_layout_.menu_layout = prefs.menu_layout;
    fold_layout_.row_place = prefs.row_place;
    fold_layout_valid_ = true;
    fold_recent_ = MenuUsage::Instance().Recent(8, MenuUsage::Today());
    auto display = BuildDisplay(prefs, base_items, prefs_changed);
    reconcile_stats_ = {};
    pending_stats_ = {};
    may_grow_at_open_ = deferred_base_items_ || MayGrowAfterOpen();
    late_since_ = 0;
    shown_ = display;
    return display;
}

std::vector<ui::FluentMenuItem> ContextMenuController::ReconcileDisplay(
    ContextMenuPrefs& prefs, bool& prefs_changed, uint64_t now, bool allow_growth, bool explicit_reflow) {
    if (shown_.empty()) return {};  // not a menu BuildOpenDisplay made
    const auto fresh = BuildDisplay(prefs, base_items_, prefs_changed);
    if (explicit_reflow) {
        const auto captions = [](const auto& rows) {
            std::vector<std::wstring> keys;
            for (const auto& row : rows) if (row.placement_key.starts_with(L"native-caption:"))
                keys.push_back(row.placement_key);
            return keys;
        };
        if (captions(shown_) != captions(fresh)) {
            // A full block needs a canonical reflow, including removing its
            // old caption/More copy rather than greying either out.
            pending_stats_ = {};
            return fresh;
        }
    }
    const auto shown = ShownWithPinnedHere(fresh);
    if (!allow_growth) return ReconcileCtxDisplay(shown, fresh, &pending_stats_, false);
    auto out = ReconcileCtxDisplay(shown, fresh, &pending_stats_);
    if (pending_stats_.late == 0 || AnswersComplete()) {
        late_since_ = 0;
        return out;
    }
    if (late_since_ == 0) late_since_ = now;
    if (now - late_since_ >= kLateBatchMs) {
        late_since_ = 0;
        return out;
    }
    // More answers are coming: patch the shown rows, keep the late ones for
    // a single growth step.
    return ReconcileCtxDisplay(shown, fresh, &pending_stats_, false);
}

// Apply explicit moves in both directions without disturbing unrelated rows.
// Newly pinned rows take their fresh places; unpinned rows leave at once. Every other
// row stays where it is (ReconcileCtxDisplay maps the fresh contents).
std::vector<ui::FluentMenuItem> ContextMenuController::ShownWithPinnedHere(
    const std::vector<ui::FluentMenuItem>& fresh) const {
    std::vector<ui::FluentMenuItem> shown = shown_;
    if (!fold_layout_valid_) return shown;
    // The key of a row pinned from 「更多」 (folded at the open), else null.
    const auto moved_key = [&](const ui::FluentMenuItem& row) -> const std::wstring* {
        if (!IsCtxPinCommand(row.context_command)) return nullptr;
        const size_t slot = CtxPinSlot(row.context_command);
        if (slot >= fold_.pin_keys.size()) return nullptr;
        const std::wstring& key = fold_.pin_keys[slot];
        const bool folded = FoldEffectivePlacement(fold_layout_, key, fold_.pin_groups[slot],
                                                   fold_.pin_open_with[slot] != 0, fold_.pin_legacy_keys[slot]) == MenuPlacement::More;
        return folded ? &key : nullptr;
    };
    const auto lower = [](const std::wstring& text) {
        std::wstring out = text;
        for (auto& c : out) c = static_cast<wchar_t>(std::towlower(c));
        return out;
    };
    bool returned_to_more = false;
    for (size_t i = shown.size(); i-- > 0;) {
        const std::wstring* key = moved_key(shown[i]);
        if (!key || fold_.here.contains(*key)) continue;
        if (shown[i].separator_after && i > 0) shown[i - 1].separator_after = true;
        shown.erase(shown.begin() + static_cast<std::ptrdiff_t>(i));
        returned_to_more = true;
    }
    const auto find_shown = [&](const ui::FluentMenuItem& row) {
        const std::wstring want = lower(row.text);
        for (size_t i = 0; i < shown.size(); ++i) {
            if (!row.placement_key.empty()) {
                if (shown[i].placement_key == row.placement_key) return i;
            } else if (shown[i].placement_key.empty() && !shown[i].text.empty() && lower(shown[i].text) == want) return i;
        }
        return shown.size();
    };
    if (returned_to_more) {
        const auto is_more = [](const ui::FluentMenuItem& row) { return row.placement_key == L"pulse:context-more"; };
        const auto more = std::find_if(fresh.begin(), fresh.end(), is_more);
        if (more != fresh.end() && std::none_of(shown.begin(), shown.end(), is_more)) {
            // In an unfolded menu the very first unpin creates More. Insert it
            // now, not with late provider rows; its footer replaces root Settings.
            std::erase_if(shown, [](const auto& row) { return row.placement_key == L"pulse:context-settings"; });
            size_t before = shown.size();
            for (auto it = std::next(more); it != fresh.end(); ++it) {
                before = find_shown(*it);
                if (before < shown.size()) break;
            }
            if (before > 0) shown[before - 1].separator_after = true;
            shown.insert(shown.begin() + static_cast<std::ptrdiff_t>(before), *more);
        }
    }
    for (size_t j = 0; j < fresh.size(); ++j) {
        const std::wstring* key = moved_key(fresh[j]);
        if (!key || !fold_.here.contains(*key) || fresh[j].text.empty()) continue;
        if (find_shown(fresh[j]) < shown.size()) continue;
        size_t before = shown.size();
        for (size_t k = j; k-- > 0 && before == shown.size();)
            if (!fresh[k].text.empty()) before = find_shown(fresh[k]);
        if (before < shown.size()) {
            shown[before].separator_after = fresh[j - 1].separator_after;
            ++before;
        } else {
            // The first canonical row has no preceding anchor.
            for (size_t k = j + 1; k < fresh.size(); ++k) {
                before = find_shown(fresh[k]);
                if (before < shown.size()) break;
            }
        }
        shown.insert(shown.begin() + static_cast<std::ptrdiff_t>(before), fresh[j]);
    }
    return shown;
}

bool ContextMenuController::TryReplaceBaseFlyout(const std::wstring& text,
    std::vector<ui::FluentMenuItem> children, ContextMenuPrefs& prefs,
    const std::function<bool(std::vector<ui::FluentMenuItem>)>& accept) {
    if (!menu_open_ || shown_.empty() || !accept) return false;
    auto next_base = base_items_;
    const auto found = std::find_if(next_base.begin(), next_base.end(), [&](const auto& row) {
        return row.command == 0 && row.text == text;
    });
    if (found == next_base.end()) return false;
    found->children = std::move(children);
    bool prefs_changed = false;
    const auto fresh = BuildDisplay(prefs, next_base, prefs_changed);
    CtxReconcileStats next_stats;
    auto next_shown = ReconcileCtxDisplay(shown_, fresh, &next_stats);
    // An open descendant can reject a structural replacement. Keep the base
    // command mapping and committed display unchanged until it accepts.
    if (!accept(next_shown)) return false;
    base_items_ = std::move(next_base);
    pending_stats_ = next_stats;
    CommitDisplay(std::move(next_shown));
    return true;
}

void ContextMenuController::CommitDisplay(std::vector<ui::FluentMenuItem> shown) {
    context_diagnostics::Batch diagnostic(L"commit-display");
    diagnostic.Number(L"token", token_);
    diagnostic.Number(L"rows", shown.size());
    for (const auto& row : shown) {
        diagnostic.Row(row.enabled ? L"committed-enabled" : L"committed-disabled", row.text);
        for (const auto& child : row.children) diagnostic.Row(child.enabled ? L"committed-child-enabled" : L"committed-child-disabled", child.text);
    }
    shown_ = std::move(shown);
    // Appended rows are shown rows from now on: late adds up, greyed is the
    // current state.
    reconcile_stats_.late += pending_stats_.late;
    reconcile_stats_.greyed = pending_stats_.greyed;
    // Still waiting for their growth step: dropped if the menu closes first.
    const uint32_t withheld = pending_stats_.withheld;
    pending_stats_ = {};
    pending_stats_.withheld = withheld;
    if (withheld == 0) deferred_base_items_pending_ = false;
    NotePatchedDisplay();
    if (timing_active_) {
        timing_.late = reconcile_stats_.late;
        timing_.greyed = reconcile_stats_.greyed;
    }
}

bool ContextMenuController::ExecuteShellCommand(
    int command,
    const std::function<void()>& wait_until_ready,
    const std::function<void()>& refresh_folder) {
    if (command >= CmdShellComBase && command <= CmdShellComLast) {
        const uint32_t clicked = static_cast<uint32_t>(command - CmdShellComBase);
        bool has_snapshot = false;
        ops::ShellMenuItem snapshot;
        std::wstring snap_parent;
        auto capture_snapshot = [&](const std::vector<ops::ShellMenuItem>& source) {
            const auto parents = ParentKeys(source);
            for (size_t i = 0; i < source.size(); ++i) {
                if (source[i].id != clicked) continue;
                snapshot = source[i];
                snap_parent = parents[i];
                has_snapshot = true;
                return true;
            }
            return false;
        };
        if (!capture_snapshot(menu_com_items_))
            capture_snapshot(com_items_);
        if (token_ && has_snapshot && clicked >= kPredictedIdFirst && clicked <= kPredictedIdLast &&
            (ipc::IsArchiveProvider(snapshot.clsid, snapshot.handler) ||
             ipc::IsArchiveCommand(snap_parent, snapshot.verb, snapshot.text))) {
            if (snapshot.enabled && !snapshot.has_children && operations_.invoke &&
                query_cache_generation_ == cache_generation_) {
                if (const auto route = ArchiveRoute(com_items_, snapshot, snap_parent)) {
                    operations_.invoke(token_, route, {}, {});
                    token_ = 0;
                } else if (!com_ready_) {
                    archive_clicks_.emplace(token_, ArchiveClick{
                        std::move(snapshot), std::move(snap_parent), GetTickCount64() });
                    token_ = 0;
                }
            }
            Close();
            if (refresh_folder) refresh_folder();
            return true;
        }
        // A partial host answer already carries a stable wire route for each
        // completed handler. Do not block input waiting for unrelated handlers
        // when this exact, non-predicted leaf can already be dispatched.
        uint32_t exact_partial_id = 0;
        if (!com_ready_ && token_ && has_snapshot && snapshot.enabled &&
            !snapshot.has_children && snapshot.id != 0 &&
            !(snapshot.id >= kPredictedIdFirst && snapshot.id <= kPredictedIdLast)) {
            const auto parents = ParentKeys(com_items_);
            for (size_t i = 0; i < com_items_.size(); ++i) {
                const auto& item = com_items_[i];
                if (item.id == snapshot.id && item.enabled && !item.has_children &&
                    item.clsid == snapshot.clsid && parents[i] == snap_parent &&
                    item.child == snapshot.child && item.depth == snapshot.depth &&
                    item.text == snapshot.text && item.verb == snapshot.verb) {
                    exact_partial_id = item.id;
                    break;
                }
            }
        }
        if (exact_partial_id == 0 && !com_ready_ && wait_until_ready) wait_until_ready();
        const uint32_t live = exact_partial_id != 0 ? exact_partial_id :
                              has_snapshot ? ResolveLiveComId(snapshot, snap_parent) : 0;
        // A recycled session-local ID cannot stand in for a missing action.
        if (token_ && (live != 0 ||
                       (!com_ready_ && (!snapshot.text.empty() || !snapshot.verb.empty())))) {
            if (operations_.invoke) {
                // A live partial wire route is scoped to this host session.
                // If it disappeared, never let the host guess by label/verb.
                if (exact_partial_id != 0) operations_.invoke(token_, live, {}, {});
                else operations_.invoke(token_, live, snapshot.verb, snapshot.text);
            }
            token_ = 0;
        }
        Close();
        if (refresh_folder) refresh_folder();
        return true;
    }
    if (command >= CmdShellStaticBase && command < CmdShellComBase) {
        const int packed = command - CmdShellStaticBase;
        const size_t index = static_cast<size_t>(packed / ipc::kStaticVerbStride);
        const int child = packed % ipc::kStaticVerbStride;
        const auto& displayed = display_snapshot_valid_ ? menu_static_verbs_ : static_verbs_;
        if (index < displayed.size()) {
            const StaticVerb* verb = &displayed[index];
            const auto same = [](const StaticVerb& a, const StaticVerb& b) {
                return a.verb == b.verb && a.command == b.command &&
                       a.app_path == b.app_path && a.display == b.display &&
                       a.delegate_clsid == b.delegate_clsid &&
                       a.drop_target_clsid == b.drop_target_clsid &&
                       a.reg_key == b.reg_key && a.reg_root == b.reg_root &&
                       a.multi_select_model == b.multi_select_model &&
                       a.has_dde == b.has_dde;
            };
            const auto live = std::find_if(static_verbs_.begin(), static_verbs_.end(),
                [&](const StaticVerb& candidate) { return same(*verb, candidate); });
            auto descendant = [](auto&& self, const StaticVerb& parent, int& ordinal) -> const StaticVerb* {
                for (const auto& candidate : parent.children) {
                    if (--ordinal == 0) return &candidate;
                    if (const auto* found = self(self, candidate, ordinal)) return found;
                }
                return nullptr;
            };
            if (child > 0) {
                int ordinal = child;
                verb = descendant(descendant, *verb, ordinal);
            }
            auto contains = [&](auto&& self, const StaticVerb& parent) -> bool {
                for (const auto& candidate : parent.children)
                    if (same(*verb, candidate) || self(self, candidate)) return true;
                return false;
            };
            // Never reinterpret a displayed command after an asynchronous refresh.
            if (live == static_verbs_.end()) verb = nullptr;
            else if (verb && child > 0 && !contains(contains, *live)) verb = nullptr;
            if (verb && !verb->children.empty()) verb = nullptr;
            if (verb) {
                if (!verb->delegate_clsid.empty() && operations_.execute_shell_verb) {
                    std::vector<std::wstring> targets;
                    if (verb->multi_select_model == 2) {
                        if (!paths_.empty()) targets.push_back(paths_.front());
                    } else {
                        const size_t limit = (std::min)(paths_.size(), size_t{256});
                        targets.assign(paths_.begin(),
                                       paths_.begin() + static_cast<std::ptrdiff_t>(limit));
                    }
                    if (!targets.empty()) {
                        const std::wstring cmd_verb = L"delegate:" + verb->delegate_clsid +
                            L"\n" + verb->verb + L"\n" + std::to_wstring(verb->reg_root) +
                            L"\n" + verb->reg_key;
                        operations_.execute_shell_verb(targets, cmd_verb, background_);
                    }
                } else if (!verb->drop_target_clsid.empty() && operations_.execute_shell_verb) {
                    std::vector<std::wstring> targets;
                    if (verb->multi_select_model == 2) {
                        if (!paths_.empty()) targets.push_back(paths_.front());
                    } else {
                        const size_t limit = (std::min)(paths_.size(), size_t{256});
                        targets.assign(paths_.begin(),
                                       paths_.begin() + static_cast<std::ptrdiff_t>(limit));
                    }
                    if (!targets.empty()) {
                        operations_.execute_shell_verb(
                            targets, L"droptarget:" + verb->drop_target_clsid, background_);
                    }
                } else if ((verb->has_dde ||
                            (verb->command.empty() && verb->app_path.empty() &&
                             verb->verb != L"openas")) &&
                           paths_.size() > 1 && operations_.execute_shell_verb) {
                    const size_t limit = (std::min)(paths_.size(), size_t{256});
                    std::vector<std::wstring> targets(
                        paths_.begin(), paths_.begin() + static_cast<std::ptrdiff_t>(limit));
                    operations_.execute_shell_verb(targets, verb->verb, background_);
                } else {
                    constexpr size_t kMaxTargets = 16;
                    for (size_t i = 0; i < paths_.size() && i < kMaxTargets; ++i) {
                        if (!verb->app_path.empty()) {
                            if (operations_.open_with_app)
                                operations_.open_with_app(verb->app_path, paths_[i]);
                        } else if (!verb->command.empty() && !ShellOwnsStaticVerb(verb->verb)) {
                            if (operations_.execute_command)
                                operations_.execute_command(verb->command, paths_[i]);
                        } else if (operations_.execute_verb) {
                            operations_.execute_verb(paths_[i], verb->verb);
                        }
                        if (verb->verb == L"openas" || verb->multi_select_model == 2) break;
                    }
                }
            }
        }
        Close();
        if (refresh_folder) refresh_folder();
        return true;
    }
    Close();
    return false;
}

bool ContextMenuController::RequestStaticPrefetch(const std::wstring& extension) {
    if (extension.empty() || static_pending_.contains(extension)) return false;
    const auto cached = static_cache_.find(extension);
    // Rows seeded from the on-disk cache still get one live pass: the cache can
    // be older than the enumeration code (that is how 打开方式 went missing).
    if (cached != static_cache_.end() && !static_seeded_.contains(extension)) return false;
    static_pending_.insert(extension);
    return true;
}

bool ContextMenuController::RequestStaticRevalidate(const std::wstring& extension, uint64_t now) {
    if (extension.empty() || static_pending_.contains(extension) ||
        !static_cache_.contains(extension))
        return false;
    const auto read = static_read_at_.find(extension);
    if (read != static_read_at_.end() && now - read->second < kStaticRevalidateMs) return false;
    static_read_at_[extension] = now;
    static_pending_.insert(extension);
    return true;
}

void ContextMenuController::MergeStaticCache(
    std::unordered_map<std::wstring, std::vector<StaticVerb>> entries) {
    for (auto& [extension, verbs] : entries) {
        if (static_cache_.contains(extension)) continue;
        // Rows with empty display text (written by a build without resources)
        // would be dropped by the menu anyway; drop them here and let the live
        // enumeration replace the rest.
        verbs.erase(std::remove_if(verbs.begin(), verbs.end(),
                                   [](const StaticVerb& v) { return v.display.empty(); }),
                    verbs.end());
        static_cache_.emplace(extension, std::move(verbs));
        static_seeded_.insert(std::move(extension));
    }
}

bool ContextMenuController::CompleteStaticVerbs(const std::wstring& extension,
                                                std::vector<StaticVerb> verbs,
                                                uint32_t generation) {
    // Read before the registry changed: it must neither fill the fresh cache
    // nor clear a newer request for the same extension.
    if (generation != cache_generation_) return false;
    static_pending_.erase(extension);
    static_seeded_.erase(extension);
    auto& cached = static_cache_[extension];
    ReuseStaticIcons(verbs, cached);
    const bool same = SameStaticVerbs(cached, verbs);
    if (!same) cached = std::move(verbs);
    if (extension_ != extension) return false;
    if (same && SameStaticVerbs(static_verbs_, cached)) return false;
    static_verbs_ = cached;
    return true;
}

void ContextMenuController::InvalidateCaches() {
    ++cache_generation_;
    if (operations_.close) {
        for (const auto& entry : archive_clicks_) operations_.close(entry.first);
    }
    archive_clicks_.clear();
    if (draining_.token != 0 && operations_.close) operations_.close(draining_.token);
    draining_ = {};
    static_cache_.clear();
    static_seeded_.clear();
    com_cache_.clear();
    com_layout_loaded_ = false;
    com_layout_dirty_ = false;
    static_pending_.clear();
    static_read_at_.clear();
}

bool ContextMenuController::SeedComItemsFromCache() {
    if (com_ready_ || !com_items_.empty()) return false;
    const bool multi = paths_.size() > 1;
    const auto found = com_cache_.find(CacheKey(background_, extension_, multi));
    if (found != com_cache_.end() && !found->second.rows.empty()) {
        found->second.used = ++com_use_clock_;
        com_items_ = found->second.rows;
    } else if (!BorrowComRows(multi)) {
        return false;
    }
    uint32_t next = kPredictedIdFirst;
    for (auto& item : com_items_) {
        item.text = ExpandCtxLabel(item.text, names_);
        if (item.id == 0) continue;
        item.id = next <= kPredictedIdLast ? next++ : 0;
    }
    com_predicted_ = true;
    return true;
}

// A file type without a layout of its own (its first right-click, or its
// registry keys changed): most of its rows come from the handlers every file
// runs (* and AllFilesystemObjects: Send to, Share, cloud and chat tools), and
// an extensionless file runs only those. Painting them makes the first menu of
// a type grow by its own handlers' rows at most instead of by all of them; the
// live answer replaces them like any predicted rows. Without an extensionless
// layout, the rows every cached file type agrees on stand in.
bool ContextMenuController::BorrowComRows(bool multi) {
    if (background_ || extension_.size() < 2 || extension_[0] != L'.') return false;
    if (const auto plain = com_cache_.find(CacheKey(false, std::wstring(), multi));
        plain != com_cache_.end() && !plain->second.rows.empty()) {
        com_items_ = plain->second.rows;
        return true;
    }
    std::vector<const ComLayout*> types;
    for (const auto& [key, layout] : com_cache_) {
        if (key.size() < 2 || key[0] != L'.' || layout.rows.empty()) continue;
        if ((key.find(L'|') != std::wstring::npos) != multi) continue;
        types.push_back(&layout);
    }
    if (types.size() < 2) return false;
    const ComLayout* newest = *std::max_element(
        types.begin(), types.end(),
        [](const ComLayout* a, const ComLayout* b) { return a->used < b->used; });
    const auto same = [](const ops::ShellMenuItem& a, const ops::ShellMenuItem& b) {
        return a.depth == b.depth && a.child == b.child && a.has_children == b.has_children &&
               a.verb == b.verb && a.text == b.text && _wcsicmp(a.clsid.c_str(), b.clsid.c_str()) == 0;
    };
    for (const auto& row : newest->rows) {
        const bool everywhere = std::all_of(types.begin(), types.end(), [&](const ComLayout* t) {
            return std::any_of(t->rows.begin(), t->rows.end(),
                               [&](const ops::ShellMenuItem& other) { return same(row, other); });
        });
        if (everywhere) com_items_.push_back(row);
    }
    return !com_items_.empty();
}

void ContextMenuController::StoreLayout(const std::wstring& key,
                                        const std::vector<ops::ShellMenuItem>& items,
                                        const CtxNames& names,
                                        const std::vector<ops::ShellMenuHandlerStatus>& handlers) {
    std::vector<ops::ShellMenuItem> rows = items;
    for (auto& row : rows) row.text = TemplateCtxLabel(row.text, names);
    auto& stored = com_cache_[key];
    if (!handlers.empty()) {
        rows = MergeCtxHandlerShards(stored.rows, rows, handlers);
        if (MergeCtxHandlerStats(stored.handlers, handlers)) com_layout_dirty_ = true;
    }
    ReuseComIcons(rows, stored.rows);
    if (!SameLayoutRows(stored.rows, rows)) com_layout_dirty_ = true;
    // Pixels are intentionally absent from the disk layout, but a later live
    // answer must refresh them in memory even when labels and structure match.
    stored.rows = std::move(rows);
    stored.used = ++com_use_clock_;
}

size_t ContextMenuController::MergeComLayout(CtxLayoutMap layout) {
    size_t added = 0;
    for (auto& [key, entry] : layout) {
        if (entry.rows.empty() || com_cache_.contains(key)) continue;
        com_cache_.emplace(key, ComLayout{ std::move(entry.rows), 0, std::move(entry.handlers) });
        ++added;
    }
    com_layout_loaded_ = true;
    // The query already running when the layout landed may paint from it.
    if (token_ != 0 && !com_ready_ && com_items_.empty() && !menu_open_)
        SeedComItemsFromCache();
    return added;
}

CtxLayoutMap ContextMenuController::ComLayoutSnapshot() const {
    std::vector<std::pair<uint64_t, const std::wstring*>> order;
    order.reserve(com_cache_.size());
    for (const auto& [key, layout] : com_cache_)
        if (!layout.rows.empty()) order.emplace_back(layout.used, &key);
    std::sort(order.begin(), order.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    if (order.size() > kCtxLayoutMaxKeys) order.resize(kCtxLayoutMaxKeys);
    CtxLayoutMap out;
    out.reserve(order.size());
    for (const auto& entry : order) {
        const auto& layout = com_cache_.at(*entry.second);
        out.emplace(*entry.second, CtxLayoutEntry{ layout.rows, layout.handlers });
    }
    return out;
}

const CtxHandlerStats* ContextMenuController::ComHandlerStats(const std::wstring& key) const {
    const auto found = com_cache_.find(key);
    return found == com_cache_.end() ? nullptr : &found->second.handlers;
}

std::vector<std::pair<std::wstring, uint32_t>> ContextMenuController::ComHandlerTimes() const {
    std::vector<std::pair<std::wstring, uint32_t>> out;
    for (const auto& [key, layout] : com_cache_) {
        for (const CtxHandlerStat& stat : layout.handlers) {
            if (stat.clsid.empty()) continue;
            const auto found = std::find_if(out.begin(), out.end(), [&](const auto& timed) {
                return timed.first.size() == stat.clsid.size() &&
                       CompareStringOrdinal(timed.first.c_str(), static_cast<int>(timed.first.size()),
                                            stat.clsid.c_str(), static_cast<int>(stat.clsid.size()),
                                            TRUE) == CSTR_EQUAL;
            });
            if (found == out.end()) out.emplace_back(stat.clsid, stat.elapsed_ms);
            else found->second = (std::max)(found->second, stat.elapsed_ms);
        }
    }
    return out;
}

std::map<std::wstring, std::vector<std::wstring>> ContextMenuController::ComHandlerLabels() const {
    std::map<std::wstring, std::vector<std::wstring>> out;
    // Sorted keys keep the order of the rows stable between calls.
    std::vector<const std::wstring*> keys;
    for (const auto& [key, layout] : com_cache_) keys.push_back(&key);
    std::sort(keys.begin(), keys.end(), [](const std::wstring* a, const std::wstring* b) { return *a < *b; });
    const CtxNames placeholder{L"\u2026", L"\u2026", L"\u2026"};
    for (const std::wstring* key : keys) {
        for (const ops::ShellMenuItem& row : com_cache_.at(*key).rows) {
            if (row.child || row.clsid.empty() || row.text.empty()) continue;
            std::wstring text = ExpandCtxLabel(row.text, placeholder);
            text.erase(std::remove(text.begin(), text.end(), L'&'), text.end());
            if (text.empty()) continue;
            auto& list = out[row.clsid];
            if (std::find(list.begin(), list.end(), text) == list.end()) list.push_back(std::move(text));
        }
    }
    return out;
}

ContextMenuController::QueryCompletion ContextMenuController::CompleteComQuery(
    uint32_t token, std::vector<ops::ShellMenuItem> items, uint64_t completed_at,
    bool partial, std::vector<ops::ShellMenuHandlerStatus> handlers) {
    QueryCompletion result;
    if (const auto pending = archive_clicks_.find(token); pending != archive_clicks_.end()) {
        const auto& click = pending->second;
        const bool expired = completed_at > click.since && completed_at - click.since > kDrainMs;
        const auto id = expired ? 0 : ArchiveRoute(items, click.leaf, click.parent);
        if (id || expired || !partial) {
            archive_clicks_.erase(pending);
            if (id && operations_.invoke) operations_.invoke(token, id, {}, {});
            else if (partial && operations_.close) operations_.close(token);
        }
        // This answer is not for the visible menu. The caller closes a
        // rejected final answer; a queued invoke consumes its token first.
        return result;
    }
    if (token != 0 && token == draining_.token && token != token_) {
        if (!partial) {
            if (draining_.generation == cache_generation_)
                StoreLayout(draining_.key, items, draining_.names, handlers);
            draining_ = {};
        }
        return result;
    }
    if (token == 0 || token != token_) return result;
    context_diagnostics::Batch diagnostic(L"complete-com");
    diagnostic.Number(L"token", token);
    diagnostic.Number(L"partial", partial);
    diagnostic.Number(L"rows", items.size());
    diagnostic.Number(L"predicted", com_predicted_);
    result.accepted = true;
    result.partial = partial;
    result.cache_key = CacheKey(background_, extension_, paths_.size() > 1);
    ReuseComIcons(items, com_items_);
    if (const auto cached = com_cache_.find(result.cache_key); cached != com_cache_.end())
        ReuseComIcons(items, cached->second.rows);
    // Without handler states a partial snapshot only holds the handlers that
    // finished inside the host's fast budget, so it must feed this session
    // and nothing else: caching an incomplete list made packaged verbs
    // (WinRAR and friends) show up on one right-click and vanish on the next.
    // With them the unfinished handlers keep their stored rows, so partial
    // answers are stored too.
    const bool shards = !handlers.empty();
    // A registry change does not reinterpret commands already on screen, but
    // its old session must not repopulate the invalidated cache or be reused.
    const bool cache_current = query_cache_generation_ == cache_generation_;
    if (shards) {
        if (cache_current) StoreLayout(result.cache_key, items, names_, handlers);
        if (partial) {
            com_items_ = MergeCtxHandlerShards(com_items_, items, handlers);
        } else {
            com_items_ = std::move(items);
            com_predicted_ = false;
        }
    } else if (partial && com_predicted_) {
        com_items_ = OverlayLiveRows(std::move(com_items_), items);
    } else {
        com_items_ = std::move(items);
        com_predicted_ = false;
    }
    if (!partial) {
        if (!shards && cache_current) StoreLayout(result.cache_key, com_items_, names_);
        com_ready_ = true;
        if (timing_active_ && menu_open_ && completed_at >= opened_at_) {
            timing_.live_after_open_ms = static_cast<int32_t>(std::min<uint64_t>(
                completed_at - opened_at_, INT32_MAX));
        }
        if (query_started_at_ != 0 && completed_at >= query_started_at_) {
            result.elapsed_ms = static_cast<uint32_t>(std::min<uint64_t>(
                completed_at - query_started_at_, UINT32_MAX));
        }
    }
    return result;
}

std::vector<ShellMenuEntry> ContextMenuController::ComposeEntries(
    ContextMenuPrefs& prefs, bool& prefs_changed) const {
    context_diagnostics::Batch diagnostic(L"compose-input");
    for (const auto& row : static_verbs_) diagnostic.Row(L"static", row.display);
    for (const auto& row : com_items_) { diagnostic.Row(row.child ? L"com-child" : L"com", row.text); diagnostic.Row(L"clsid", row.clsid); }
    std::vector<ShellMenuEntry> entries;
    entries.reserve(static_verbs_.size() + com_items_.size());
    // Compare only fully composed roots. A partial or invalid submenu
    // must not displace the working picker. Prefer an enabled flyout.
    size_t picker = SIZE_MAX;
    auto append_root = [&](ShellMenuEntry&& row) {
        if (IsOpenWithRow(row) && !row.text.empty()) {
            if (picker != SIZE_MAX) {
                auto& current = entries[picker];
                if ((!current.enabled && row.enabled) ||
                    (row.enabled == current.enabled && current.children.empty() && !row.children.empty()))
                    current = std::move(row);
                return;
            }
            picker = entries.size();
        }
        entries.push_back(std::move(row));
    };
    const bool multi = paths_.size() > 1;
    for (size_t i = 0; i < static_verbs_.size() && i < static_cast<size_t>(ipc::kMaxStaticVerbParents);
         ++i) {
        const auto& verb = static_verbs_[i];
        ShellMenuEntry entry;
        entry.text = verb.display;
        entry.mnemonic = verb.mnemonic;
        entry.verb = verb.verb;
        entry.source_identity = L"registry:" + std::to_wstring(verb.reg_root) + L":" + ipc::ToLowerVerb(verb.reg_key);
        if (ipc::ToLowerVerb(verb.verb) == L"__openwith" && !verb.app_path.empty()) {
            // MRU shortcuts have no shell verb key. Scope their identity to
            // file type and application, not the mutable label or MRU slot.
            auto application = ipc::ToLowerVerb(verb.app_path);
            std::replace(application.begin(), application.end(), L'/', L'\\');
            entry.source_identity = L"openwith:" + ipc::ToLowerVerb(extension_) + L"|" + application;
        }
        entry.icon = verb.icon_pixels;
        int ordinal = 0;
        auto children = [&](auto&& self, const std::vector<StaticVerb>& source) -> std::vector<ShellMenuEntry> {
            std::vector<ShellMenuEntry> rows;
            for (const auto& child : source) {
                if (ordinal >= ipc::kMaxSubmenuChildren) break;
                const int slot = ++ordinal;
                ShellMenuEntry row;
                row.text = child.display;
                row.mnemonic = child.mnemonic;
                row.verb = child.verb;
                if (!child.reg_key.empty()) row.source_identity = L"registry:" + std::to_wstring(child.reg_root) + L":" + ipc::ToLowerVerb(child.reg_key);
                row.icon = child.icon_pixels;
                row.children = self(self, child.children);
                if (multi && child.multi_select_model == 2) continue;
                if (!child.children.empty() && row.children.empty()) continue;
                if (row.children.empty()) row.command = CmdShellStaticBase +
                    static_cast<int>(i) * ipc::kStaticVerbStride + slot;
                rows.push_back(std::move(row));
            }
            return rows;
        };
        entry.children = children(children, verb.children);
        if (multi && verb.multi_select_model == 2) continue;
        if (verb.children.empty()) entry.command = CmdShellStaticBase +
            static_cast<int>(i) * ipc::kStaticVerbStride;
        else if (entry.children.empty()) continue;
        append_root(std::move(entry));
    }
    auto row_depth = [](const ops::ShellMenuItem& row) -> size_t {
        return row.depth ? row.depth : row.child ? 1 : 0;
    };
    auto compose = [&](auto&& self, size_t& index, size_t depth) -> std::vector<ShellMenuEntry> {
        std::vector<ShellMenuEntry> rows;
        while (index < com_items_.size() && row_depth(com_items_[index]) >= depth) {
            const auto& item = com_items_[index++];
            if (row_depth(item) != depth) continue;
            ShellMenuEntry entry = ComEntry(item, item.has_children ? 0 :
                CmdShellComBase + static_cast<int>(item.id));
            if (item.has_children) {
                entry.children = self(self, index, depth + 1);
                if (depth == 0 && IsOpenWithRow(entry)) entry.from_com = false;
                if (entry.children.empty()) continue;
            } else if (item.id == 0 || item.id > 0x7FFF) continue;
            if (!entry.text.empty()) rows.push_back(std::move(entry));
        }
        return rows;
    };
    size_t com_index = 0;
    auto com_entries = compose(compose, com_index, 0);
    for (auto& entry : com_entries) append_root(std::move(entry));

    prefs_changed = false;
    std::unordered_set<std::wstring> recorded_handlers;
    for (const auto& entry : entries) {
        const bool flyout = !entry.children.empty();
        if (!flyout && ipc::IsCompressTopLevel(entry.text)) {
            if (prefs.RecordSeen(ipc::CompressCatalogKey(), ipc::CompressCatalogText(),
                                 false, ipc::CtxMenuCategory::Software, entry.from_com))
                prefs_changed = true;
            continue;
        }
        if (flyout && entry.clsid.empty() &&
            ipc::ToLowerVerb(entry.text) == ipc::ToLowerVerb(l10n::Cn(ipc::CompressFlyoutText()))) {
            if (prefs.RecordSeen(ipc::CompressCatalogKey(), ipc::CompressCatalogText(),
                                 true, ipc::CtxMenuCategory::Software, true))
                prefs_changed = true;
            continue;
        }
        if (!entry.clsid.empty()) {
            if (!recorded_handlers.insert(ipc::ToLowerVerb(entry.clsid)).second)
                continue;
            const std::wstring name = !entry.text.empty() ? entry.text : entry.handler;
            const auto category = ipc::ClassifyExplorerItem(entry.verb, entry.text, flyout);
            if (prefs.RecordSeen(ipc::HandlerCatalogKey(entry.clsid), name, flyout,
                                 category, entry.from_com))
                prefs_changed = true;
            continue;
        }
        const auto category = ipc::ClassifyExplorerItem(entry.verb, entry.text, flyout);
        if (prefs.RecordSeen(ipc::CatalogKey(entry.text, flyout), entry.text, flyout,
                             category, entry.from_com)) {
            prefs_changed = true;
        }
    }
    // Discover the same compression grouping/ranking users actually receive,
    // before applying their hides. Hidden descendants remain recoverable.
    ContextMenuPrefs discovery;
    discovery.persist = false;
    const auto discovered = ApplyExplorerPrefs(discovery, entries);
    std::vector<SeenMenuItem> catalog;
    RecordMenuNodes(catalog, discovered);
    prefs_changed = prefs.RecordSeenNodes(std::move(catalog)) || prefs_changed;
    return entries;
}

const ops::ShellMenuItem* ContextMenuController::FindComItem(uint32_t id) const {
    return FindComItemIn(com_items_, id);
}

const ops::ShellMenuItem* ContextMenuController::FindComItemIn(
    const std::vector<ops::ShellMenuItem>& items, uint32_t id) const {
    for (const auto& item : items) {
        if (item.id == id) return &item;
    }
    return nullptr;
}

uint32_t ContextMenuController::FindLiveComId(const std::wstring& text) const {
    return FindLiveComId({}, text);
}

uint32_t ContextMenuController::ResolveLiveComId(
    const ops::ShellMenuItem& snapshot, const std::wstring& parent_key) const {
    const auto live_id = [&](const ops::ShellMenuItem& item) {
        return !item.has_children && item.id != 0 &&
               !(com_predicted_ && item.id >= kPredictedIdFirst && item.id <= kPredictedIdLast);
    };
    const auto parents = ParentKeys(com_items_);
    const bool snapshot_predicted =
        snapshot.id >= kPredictedIdFirst && snapshot.id <= kPredictedIdLast;
    if (snapshot.id != 0 && !snapshot_predicted) {
        for (size_t i = 0; i < com_items_.size(); ++i) {
            const auto& item = com_items_[i];
            if (item.id == snapshot.id && live_id(item) &&
                item.clsid == snapshot.clsid && parents[i] == parent_key &&
                item.child == snapshot.child && item.depth == snapshot.depth &&
                item.text == snapshot.text && item.verb == snapshot.verb)
                return item.id;
        }
    }
    for (size_t i = 0; i < com_items_.size(); ++i) {
        const auto& item = com_items_[i];
        if (live_id(item) && item.clsid == snapshot.clsid && parents[i] == parent_key &&
            item.child == snapshot.child && item.depth == snapshot.depth &&
            item.verb == snapshot.verb && item.text == snapshot.text)
            return item.id;
    }
    if (!snapshot.text.empty()) {
        for (size_t i = 0; i < com_items_.size(); ++i) {
            const auto& item = com_items_[i];
            if (live_id(item) && item.clsid == snapshot.clsid && parents[i] == parent_key &&
                item.child == snapshot.child && item.depth == snapshot.depth &&
                item.text == snapshot.text)
                return item.id;
        }
    }
    if (!snapshot.verb.empty()) {
        uint32_t unique_in_parent = 0;
        int matches_in_parent = 0;
        for (size_t i = 0; i < com_items_.size(); ++i) {
            const auto& item = com_items_[i];
            if (live_id(item) && item.clsid == snapshot.clsid && parents[i] == parent_key &&
                item.child == snapshot.child && item.depth == snapshot.depth &&
                item.verb == snapshot.verb) {
                unique_in_parent = item.id;
                if (++matches_in_parent > 1) break;
            }
        }
        if (matches_in_parent == 1) return unique_in_parent;
    }
    const auto same_clsid = [&](const ops::ShellMenuItem& item) {
        return snapshot.clsid.empty() || item.clsid.empty() || item.clsid == snapshot.clsid;
    };
    if (!snapshot.verb.empty() && !snapshot.text.empty()) {
        for (const auto& item : com_items_) {
            if (live_id(item) && same_clsid(item) &&
                item.verb == snapshot.verb && item.text == snapshot.text)
                return item.id;
        }
    }
    if (!snapshot.verb.empty()) {
        uint32_t unique_global = 0;
        int matches_global = 0;
        for (const auto& item : com_items_) {
            if (live_id(item) && same_clsid(item) && item.verb == snapshot.verb) {
                unique_global = item.id;
                if (++matches_global > 1 && !snapshot.text.empty()) break;
            }
        }
        if (matches_global == 1 || (matches_global > 0 && snapshot.text.empty()))
            return unique_global;
    }
    if (!snapshot.text.empty()) {
        for (const auto& item : com_items_) {
            if (live_id(item) && same_clsid(item) && item.text == snapshot.text) return item.id;
        }
    }
    return 0;
}

uint32_t ContextMenuController::FindLiveComId(const std::wstring& verb,
                                              const std::wstring& text) const {
    ops::ShellMenuItem snapshot;
    snapshot.verb = verb;
    snapshot.text = text;
    return ResolveLiveComId(snapshot, {});
}

void ContextMenuController::OpenMenu(std::vector<ui::FluentMenuItem> base_items) {
    deferred_base_items_ = {};
    deferred_base_items_pending_ = false;
    base_items_ = std::move(base_items);
    menu_com_items_ = com_items_;
    menu_static_verbs_ = static_verbs_;
    display_snapshot_valid_ = true;
    menu_open_ = true;
    fold_ = {};
    fold_layout_valid_ = false;
}

bool ContextMenuController::PinState(const ContextMenuPrefs& prefs, int command, std::wstring& text,
                                     bool& now_top) const {
    if (!IsCtxPinCommand(command)) return false;
    const size_t slot = CtxPinSlot(command);
    if (slot >= fold_.pin_keys.size()) return false;
    text = fold_.pin_texts[slot];
    now_top = FoldEffectivePlacement(prefs, fold_.pin_keys[slot], fold_.pin_groups[slot],
                                     fold_.pin_open_with[slot] != 0, fold_.pin_legacy_keys[slot]) == MenuPlacement::Top;
    return true;
}

bool ContextMenuController::TogglePin(ContextMenuPrefs& prefs, int command, std::wstring& text, bool& now_top) {
    bool was_top = false;
    if (!PinState(prefs, command, text, was_top)) return false;
    const size_t slot = CtxPinSlot(command);
    const std::wstring& key = fold_.pin_keys[slot];
    fold_.hidden_now.erase(key);
    const bool default_top = FoldDefaultTop(key, fold_.pin_groups[slot], fold_.pin_open_with[slot] != 0,
                                            prefs.menu_layout);
    now_top = !was_top;
    if (now_top) {
        if (CtxPinFromMore(command)) fold_.here.insert(key);
    } else {
        fold_.here.erase(key);
        // Explicitly unpinning also changes the current menu's frozen shape.
        // Without this, a row present on open cannot move until reopening.
        if (fold_layout_valid_) fold_layout_.SetRowPlacement(key, MenuPlacement::More);
    }
    const auto& legacy_key = fold_.pin_legacy_keys[slot];
    if (!legacy_key.empty()) prefs.SetRowPlacement(legacy_key, MenuPlacement::Default);
    // Leave a stable override even if it equals the preset: another title's
    // old pin should not resurrect an explicitly unpinned command.
    const bool stable = key.starts_with(L"native:") || key.starts_with(L"native-group:") || key.starts_with(L"n:");
    prefs.SetRowPlacement(key, !stable && now_top == default_top ? MenuPlacement::Default
                  : now_top ? MenuPlacement::Top : MenuPlacement::More);
    return true;
}

bool ContextMenuController::HidePinRow(ContextMenuPrefs& prefs, int command, std::wstring& text) {
    bool top = false;
    if (!PinState(prefs, command, text, top)) return false;
    const size_t slot = CtxPinSlot(command);
    const std::wstring& key = fold_.pin_keys[slot];
    BuiltinMenuItem builtin = BuiltinMenuItem::Count;
    if (key.rfind(L"b:", 0) == 0) {
        for (int i = 0; i < kBuiltinMenuItemCount; ++i)
            if (BuiltinMenuKey(static_cast<BuiltinMenuItem>(i)) == std::wstring_view(key).substr(2))
                builtin = static_cast<BuiltinMenuItem>(i);
    }
    if (builtin != BuiltinMenuItem::Count) prefs.SetBuiltinVisible(builtin, false);
    else prefs.SetRowPlacement(key, MenuPlacement::Hidden);
    fold_.hidden_now.insert(key);
    fold_.here.erase(key);
    return true;
}

std::wstring ContextMenuController::UsageKeyForCommand(int command) const {
    if (command == 0 || IsCtxPinCommand(command)) return {};
    const auto it = fold_.command_keys.find(command);
    return it == fold_.command_keys.end() ? std::wstring{} : it->second;
}

void ContextMenuController::RecordUsage(int command) const {
    const std::wstring key = UsageKeyForCommand(command);
    if (!key.empty()) MenuUsage::Instance().Record(key);
}

void ContextMenuController::DeferBaseItems(std::function<std::vector<ui::FluentMenuItem>()> resolve) {
    deferred_base_items_ = std::move(resolve);
}

void InsertNativeContextRows(std::vector<ui::FluentMenuItem>& items,
                             std::vector<ui::FluentMenuItem> rows) {
    if (rows.empty()) return;
    auto at = std::find_if(items.begin(), items.end(), [](const auto& row) { return row.command == CmdCopyPath; });
    if (at == items.end())
        at = std::find_if(items.begin(), items.end(), [](const auto& row) { return row.command == CmdProperties; });
    if (at != items.begin()) std::prev(at)->separator_after = true;
    if (at != items.end()) rows.back().separator_after = true;
    items.insert(at, std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end()));
}

bool ContextMenuController::AppendDeferredBaseItems() {
    if (!menu_open_) return false;
    if (deferred_base_items_) {
        auto resolve = std::move(deferred_base_items_);
        deferred_base_items_ = {};
        auto rows = resolve();
        if (!rows.empty()) {
            InsertNativeContextRows(base_items_, std::move(rows));
            deferred_base_items_pending_ = true;
        }
    }
    return deferred_base_items_pending_;
}

void ContextMenuController::BeginTiming(uint32_t input_to_open_ms, size_t rows,
                                        bool seeded, uint64_t now) {
    timing_ = {};
    timing_.key = extension_;
    timing_.background = background_;
    timing_.input_to_open_ms = input_to_open_ms;
    timing_.rows_open = static_cast<uint32_t>(rows);
    timing_.seeded = seeded;
    timing_.live_at_open = com_ready_;
    timing_.may_grow = may_grow_at_open_;
    display_rows_ = rows;
    opened_at_ = now;
    timing_active_ = true;
}

void ContextMenuController::NoteDisplayUpdate(size_t rows, uint64_t now) {
    if (!timing_active_) return;
    ++timing_.refreshes;
    if (rows != display_rows_) ++timing_.grew;
    display_rows_ = rows;
    constexpr uint32_t kTraceEntries = 24;
    if (timing_.refreshes <= kTraceEntries) {
        if (!timing_.trace.empty()) timing_.trace += ' ';
        timing_.trace += std::to_string(now >= opened_at_ ? now - opened_at_ : 0) + ':' +
                         std::to_string(rows);
    }
}

bool ContextMenuController::TakeTiming(bool shell_command, CtxMenuTiming& out) {
    if (!timing_active_) return false;
    timing_active_ = false;
    timing_.rows_final = static_cast<uint32_t>(display_rows_);
    // Late rows of an answer the open menu could not take (a visible flyout
    // was changing): the stored layout has them for the next menu.
    timing_.dropped = pending_stats_.late + pending_stats_.withheld;
    context_diagnostics::Batch diagnostic(L"menu-final-timing");
    diagnostic.Number(L"token", token_);
    diagnostic.Number(L"rows", timing_.rows_final);
    diagnostic.Number(L"late", reconcile_stats_.late);
    diagnostic.Number(L"greyed", reconcile_stats_.greyed);
    diagnostic.Number(L"dropped", timing_.dropped);
    timing_.shell_command = shell_command;
    out = std::move(timing_);
    timing_ = {};
    return true;
}

void ContextMenuController::ScheduleFolderRefresh(uint64_t now) noexcept {
    refresh_at_ = now + 400;
    refresh_again_at_ = now + 1600;
}

int ContextMenuController::ConsumeDueRefreshes(uint64_t now) noexcept {
    int due = 0;
    if (refresh_at_ != 0 && now >= refresh_at_) {
        refresh_at_ = 0;
        ++due;
    }
    if (refresh_again_at_ != 0 && now >= refresh_again_at_) {
        refresh_again_at_ = 0;
        ++due;
    }
    return due;
}

} // namespace pulse::app
