// ctx_menu_util.h — Shared context-menu verb filtering / text helpers.
//
// Used by pulse_shell.exe (filters QueryContextMenu output before it goes on
// the wire) and by the pulse.exe self-test (the HMENU walk itself is host-only,
// but the filtering rules are pure and asserted here). Header-only on purpose.
#pragma once
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::ipc {

inline std::wstring ToLowerVerb(std::wstring_view v) {
    std::wstring out(v);
    for (auto& c : out) c = static_cast<wchar_t>(std::towlower(c));
    return out;
}

// Canonical verbs Pulse already provides natively. These are dropped from the
// Explorer section so the merged menu has no duplicates; a verb Pulse has no
// row for must never be listed here, or the menu ends up shorter than
// Explorer's (固定到"开始"屏幕 has no Pulse row, so the Start pins stay).
// `background` = folder background menu (paste/new-area rules).
inline bool IsBuiltinContextVerb(std::wstring_view verb, bool background) {
    const std::wstring v = ToLowerVerb(verb);
    if (v.empty()) return false;
    static constexpr std::wstring_view kCommon[] = {
        L"open", L"opennewprocess", L"opennewwindow", L"opennewtab",
        L"explore", L"openas", L"cut", L"copy", L"paste", L"pastelink",
        L"delete", L"rename", L"properties", L"copyaspath",
        L"pintohome", L"pulsetags", // Pulse already exposes its native tag picker.
    };
    for (auto k : kCommon)
        if (v == k) return true;
    if (background) {
        static constexpr std::wstring_view kBackground[] = {
            L"undo", L"redo", L"refresh", L"view", L"arrange",
            L"sortby", L"groupby", L"viewcustomwizard", L"wallpaper",
        };
        for (auto k : kBackground)
            if (v == k) return true;
    }
    return false;
}

// Explorer's 打开方式 flyout (the "Open With" handler). It is kept whole —
// recommended apps plus 选择其他应用 — and replaces Pulse's static 打开方式… row
// once it arrives, so the list matches Explorer instead of a registry guess.
inline bool IsOpenWithSubmenuVerb(std::wstring_view verb) {
    const std::wstring v = ToLowerVerb(verb);
    return v == L"openas" || v == L"open with";
}

// Rows only the default Shell menu produces (no registry verb or extension
// owns them, or the owning extension adds them only inside that menu). The
// SendTo worker already builds that menu for 发送到, so these are taken from it
// and invoked through it: Explorer's own implementation. 创建快捷方式, a drive's
// 格式化, and 向右/向左旋转 (ShellImagePreview adds no row on its own).
inline bool IsDefaultMenuExtraVerb(std::wstring_view verb) {
    const std::wstring v = ToLowerVerb(verb);
    return v == L"link" || v == L"format" || v == L"rotate90" || v == L"rotate270";
}

// Explorer offers no 打开方式 for programs and scripts it runs itself (the Open
// With extension adds nothing for them), so neither does Pulse's static row.
inline bool OffersOpenWith(std::wstring_view ext) {
    const std::wstring e = ToLowerVerb(ext);
    static constexpr std::wstring_view kRunnable[] = {
        L".exe", L".com", L".bat", L".cmd", L".pif", L".scr",
    };
    for (auto k : kRunnable)
        if (e == k) return false;
    return true;
}

// Menu display text -> clean row text: strip '&' accelerator markers and any
// "\tCtrl+X" shortcut suffix.
inline std::wstring CleanMenuText(std::wstring_view raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == L'\t') break;
        if (raw[i] == L'&') {
            // "&&" means a literal ampersand; a single '&' marks the mnemonic.
            if (i + 1 < raw.size() && raw[i + 1] == L'&') {
                out += L'&';
                ++i;
            }
            continue;
        }
        out += raw[i];
    }
    // CJK menu items often carry "(&O)" mnemonics; after dropping '&' this
    // leaves "(O)" which is Explorer-authentic, keep it. Trim edges only.
    while (!out.empty() && out.back() == L' ') out.pop_back();
    size_t start = 0;
    while (start < out.size() && out[start] == L' ') ++start;
    return out.substr(start);
}

// Access key of a raw menu label: the character after a single '&' (before
// any "\tCtrl+X" suffix), upper-cased; 0 when the label has none. Pairs with
// CleanMenuText, which drops the marker from the visible text.
inline wchar_t MenuMnemonic(std::wstring_view raw) {
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == L'\t') break;
        if (raw[i] != L'&') continue;
        if (i + 1 >= raw.size()) break;
        if (raw[i + 1] == L'&') {
            ++i;
            continue;
        }
        const wchar_t key = raw[i + 1];
        if (key == L'\t' || std::iswspace(key)) return 0;
        return static_cast<wchar_t>(std::towupper(key));
    }
    return 0;
}

// Static-verb/cache width; the native COM flyout walk uses the tree budget.
inline constexpr int kMaxSubmenuChildren = 16;
inline constexpr int kMaxMenuDepth = 16;
inline constexpr int kMaxMenuTreeRows = 512;
// Static-verb command packing: parent index * stride + child (0 = parent).
// Stays inside CmdShellStaticBase..CmdShellComBase (2000 slots).
inline constexpr int kStaticVerbStride = kMaxSubmenuChildren + 1;
inline constexpr int kMaxStaticVerbParents = 2000 / kStaticVerbStride;
inline constexpr wchar_t kFolderVerbKey[] = L":folder";
inline constexpr wchar_t kDriveVerbKey[] = L":drive";
inline constexpr wchar_t kBackgroundVerbKey[] = L":bg";

inline bool IsLocationVerbKey(std::wstring_view key) {
    return key == kFolderVerbKey || key == kDriveVerbKey || key == kBackgroundVerbKey;
}

struct StaticVerbRegFlags {
    bool legacy_disable = false;
    bool programmatic = false;
    bool extended = false;
    bool has_command = false;
    bool has_delegate_execute = false;
    bool has_explorer_command = false;
    bool has_subcommands = false;
    bool has_extended_subcommands_key = false;
    bool has_drop_target = false;
    bool has_dde = false;
};

inline bool KeepStaticVerb(const StaticVerbRegFlags& flags) {
    if (flags.legacy_disable || flags.programmatic || flags.extended) return false;
    return flags.has_command || flags.has_delegate_execute ||
           flags.has_explorer_command || flags.has_subcommands ||
           flags.has_extended_subcommands_key || flags.has_drop_target ||
           flags.has_dde;
}

// A delegate/Explorer command is the real Shell action; a sibling
// command value can be only a placeholder (e.g. Explorer.exe for the
// Windows Set as desktop background verb). Never launch that fallback
// directly when a Shell handler is registered.
inline bool UseStaticVerbCommand(const StaticVerbRegFlags& flags) {
    return flags.has_command && !flags.has_delegate_execute &&
           !flags.has_explorer_command && !flags.has_drop_target &&
           !flags.has_dde;
}

// One row in a COM flyout after QueryContextMenu. Nested submenus are flattened
// one extra level into leaves so share apps (泛泰快传) are not dropped.
struct CtxFlyoutChild {
    uint32_t id = 0;
    bool enabled = true;
    bool nested = false;
    std::wstring verb;
    std::wstring text;
    std::vector<CtxFlyoutChild> nested_leaves;
};

inline void FlattenFlyoutChildren(const std::vector<CtxFlyoutChild>& children,
                                  bool background,
                                  std::vector<CtxFlyoutChild>& leaves,
                                  int max_children = kMaxSubmenuChildren) {
    for (const auto& child : children) {
        if (static_cast<int>(leaves.size()) >= max_children) break;
        if (child.nested) {
            for (const auto& leaf : child.nested_leaves) {
                if (static_cast<int>(leaves.size()) >= max_children) break;
                if (leaf.text.empty() || IsBuiltinContextVerb(leaf.verb, background))
                    continue;
                CtxFlyoutChild out = leaf;
                out.nested = false;
                out.nested_leaves.clear();
                leaves.push_back(std::move(out));
            }
            continue;
        }
        if (child.text.empty() || IsBuiltinContextVerb(child.verb, background)) continue;
        leaves.push_back(child);
    }
}

inline bool KeepFlyoutParentWithoutLeaves(uint32_t parent_id, uint32_t id_first,
                                          uint32_t id_last) {
    return parent_id != 0 && parent_id >= id_first && parent_id <= id_last;
}

// Categories for the Explorer fusion-zone prefs (context_menu.json). Host still
// returns the full list; the UI process decides enabled from these + overrides.
enum class CtxMenuCategory {
    Software = 0,
    Share,
    Wallpaper,
    Rotate,
    Shortcut,
    OpenWith,
    SystemExtra,
    Print,
};

enum class CtxMenuGroup {
    Software = 0,
    OpenWith,
    Share,
    System,
    Print,
};

inline bool MenuTextContainsI(std::wstring_view hay, std::wstring_view needle) {
    if (needle.empty()) return true;
    const std::wstring h = ToLowerVerb(hay);
    const std::wstring n = ToLowerVerb(needle);
    return h.find(n) != std::wstring::npos;
}

inline std::wstring_view CtxMenuCategoryId(CtxMenuCategory c) {
    switch (c) {
    case CtxMenuCategory::Share: return L"share";
    case CtxMenuCategory::Wallpaper: return L"wallpaper";
    case CtxMenuCategory::Rotate: return L"rotate";
    case CtxMenuCategory::Shortcut: return L"shortcut";
    case CtxMenuCategory::OpenWith: return L"open_with";
    case CtxMenuCategory::SystemExtra: return L"system_extra";
    case CtxMenuCategory::Print: return L"print";
    default: return L"software";
    }
}

inline CtxMenuCategory ParseCtxMenuCategory(std::wstring_view id) {
    if (id == L"share") return CtxMenuCategory::Share;
    if (id == L"wallpaper") return CtxMenuCategory::Wallpaper;
    if (id == L"rotate") return CtxMenuCategory::Rotate;
    if (id == L"shortcut") return CtxMenuCategory::Shortcut;
    if (id == L"open_with") return CtxMenuCategory::OpenWith;
    if (id == L"system_extra") return CtxMenuCategory::SystemExtra;
    if (id == L"print") return CtxMenuCategory::Print;
    return CtxMenuCategory::Software;
}

inline CtxMenuGroup GroupOf(CtxMenuCategory c) {
    switch (c) {
    case CtxMenuCategory::Share: return CtxMenuGroup::Share;
    case CtxMenuCategory::Wallpaper:
    case CtxMenuCategory::Rotate:
    case CtxMenuCategory::Shortcut:
    case CtxMenuCategory::SystemExtra: return CtxMenuGroup::System;
    case CtxMenuCategory::OpenWith: return CtxMenuGroup::OpenWith;
    case CtxMenuCategory::Print: return CtxMenuGroup::Print;
    default: return CtxMenuGroup::Software;
    }
}

// Catalog key: cleaned lowercase text, flyout vs top-level verb kept distinct.
// The shell labels the same verb differently per file type ("新建(N)" vs
// "新建(W)") and COM repeats a registry row with different spacing, so spaces and
// a single-character accelerator suffix are dropped: one catalog row then
// controls every spelling, which is what makes the per-item switches stick.
inline std::wstring NormalizeCatalogText(std::wstring_view text) {
    const std::wstring cleaned = ToLowerVerb(CleanMenuText(text));
    std::wstring t;
    t.reserve(cleaned.size());
    for (const wchar_t c : cleaned)
        if (c != L' ' && c != L'\t') t.push_back(c);
    if (t.size() >= 3 && t.back() == L')') {
        const size_t open = t.rfind(L'(');
        if (open != std::wstring::npos && t.size() - open <= 3) t.erase(open);
    }
    return t;
}

inline std::wstring CatalogKey(std::wstring_view text, bool is_flyout) {
    return (is_flyout ? L"f:" : L"v:") + NormalizeCatalogText(text);
}

inline bool IsOpenWithPickerText(std::wstring_view text) {
    const std::wstring t = ToLowerVerb(CleanMenuText(text));
    return t.find(L"打开方式") != std::wstring::npos ||
           t.find(L"開啟檔案") != std::wstring::npos ||          // zh-TW Windows
           t.find(L"選擇其他應用程式") != std::wstring::npos ||
           t.find(L"choose default") != std::wstring::npos ||
           t.find(L"open with\u2026") != std::wstring::npos ||
           t.find(L"open with...") != std::wstring::npos;
}

inline bool IsOpenWithMruText(std::wstring_view text) {
    if (IsOpenWithPickerText(text)) return false;
    const std::wstring t = ToLowerVerb(CleanMenuText(text));
    if (t.size() >= 2 && t[0] == L'用' && t.find(L"打开") != std::wstring::npos)
        return true;
    if (t.size() >= 2 && (t[0] == L'以' || t.find(L"使用") == 0) &&
        t.find(L"開啟") != std::wstring::npos)  // zh-TW: 以 X 開啟 / 使用 X 開啟
        return true;
    if (t.find(L"open with ") == 0 || t.find(L"edit with ") == 0) return true;
    return false;
}

inline const wchar_t* CompressCatalogKey() { return L"v:compress-to"; }
inline const wchar_t* CompressCatalogText() { return L"压缩为…"; }
inline const wchar_t* CompressFlyoutText() { return L"压缩"; }

inline std::wstring HandlerCatalogKey(std::wstring_view clsid) {
    return L"h:" + ToLowerVerb(clsid);
}
inline bool IsHandlerCatalogKey(std::wstring_view key) {
    return key.size() > 2 && key[0] == L'h' && key[1] == L':';
}
inline std::wstring HandlerClsidFromKey(std::wstring_view key) {
    return IsHandlerCatalogKey(key) ? std::wstring(key.substr(2)) : std::wstring{};
}
// The standalone SendTo extension (#77): its QueryContextMenu wraps the whole
// default Shell menu, so it is exempt from the slow-extension auto-disable —
// its worst case is an empty flyout, never a hang.
inline constexpr wchar_t kSendToHandlerClsid[] =
    L"{7ba4c740-9e81-11cf-99d3-00aa004ae837}";
inline bool IsSendToHandlerClsid(std::wstring_view clsid) {
    return ToLowerVerb(clsid) == ToLowerVerb(kSendToHandlerClsid);
}
inline std::wstring SendToHandlerCatalogKey() {
    return HandlerCatalogKey(kSendToHandlerClsid);
}
// Pulse's native 发送到 (右键菜单优化方案 C5), listed beside the SendTo slot
// as a handler of its own: disabling it in 管理右键项 goes back to the
// extension's list alone.
inline constexpr wchar_t kNativeSendToClsid[] =
    L"{50554c53-4500-4d41-4e47-0053454e4454}";
inline bool IsNativeSendToClsid(std::wstring_view clsid) {
    return ToLowerVerb(clsid) == ToLowerVerb(kNativeSendToClsid);
}
inline bool IsDisabledHandler(std::wstring_view clsid,
                              const std::vector<std::wstring>& disabled) {
    const std::wstring c = ToLowerVerb(clsid);
    if (c.empty()) return false;
    for (const auto& d : disabled)
        if (ToLowerVerb(d) == c) return true;
    return false;
}

inline bool IsCompressVendorFlyout(std::wstring_view text) {
    return MenuTextContainsI(text, L"bandizip") ||
           MenuTextContainsI(text, L"7-zip") ||
           MenuTextContainsI(text, L"7zip") ||
           MenuTextContainsI(text, L"winrar") ||
           MenuTextContainsI(text, L"nanazip") ||
           MenuTextContainsI(text, L"peazip") ||
           MenuTextContainsI(text, L"压缩") ||
           MenuTextContainsI(text, L"壓縮");
}

inline bool IsCompressTopLevel(std::wstring_view text) {
    const std::wstring t = ToLowerVerb(CleanMenuText(text));
    if (t.find(L"压缩为") != std::wstring::npos) return true;
    if (t.find(L"新建压缩包") != std::wstring::npos) return true;
    if (t.find(L"壓縮為") != std::wstring::npos || t.find(L"壓縮成") != std::wstring::npos ||
        t.find(L"壓縮至") != std::wstring::npos || t.find(L"加入壓縮檔") != std::wstring::npos)
        return true;
    if (t.find(L"compress to") != std::wstring::npos) return true;
    if (t.find(L"add to archive") != std::wstring::npos) return true;
    if (t.find(L"add to \"") != std::wstring::npos) return true;
    if (t.find(L"添加到\"") != std::wstring::npos || t.find(L"添加到「") != std::wstring::npos)
        return true;
    if (t.find(L"加入到\"") != std::wstring::npos || t.find(L"加入到「") != std::wstring::npos)
        return true;
    return false;
}

// Both cached menu clicks and the provider STA need the same archive policy.
inline bool IsArchiveProvider(std::wstring_view clsid, std::wstring_view handler) {
    if (IsCompressVendorFlyout(handler)) return true;
    const auto key = ToLowerVerb(clsid);
    return key == L"{b41db860-64e4-11d2-9906-e49fadc173ca}" ||
           key == L"{23170f69-40c1-278a-1000-000100020000}";
}

inline bool IsArchiveCommand(std::wstring_view handler, std::wstring_view verb, std::wstring_view text) {
    if (IsCompressVendorFlyout(handler) || IsCompressVendorFlyout(verb) ||
        IsCompressVendorFlyout(text) || IsCompressTopLevel(text)) return true;
    const auto label = ToLowerVerb(CleanMenuText(text));
    return label.starts_with(L"解压") || label.starts_with(L"解壓") || label.starts_with(L"extract ") ||
           ToLowerVerb(verb).starts_with(L"extract");
}

inline CtxMenuCategory ClassifyExplorerItem(std::wstring_view verb,
                                            std::wstring_view text,
                                            bool is_flyout) {
    const std::wstring v = ToLowerVerb(verb);
    const std::wstring t = ToLowerVerb(CleanMenuText(text));

    if (v == L"print" || t == L"打印" || t == L"列印" || t == L"print" ||
        t.find(L"打印(") == 0 || t.find(L"列印(") == 0 || t.find(L"print(") == 0)
        return CtxMenuCategory::Print;

    if (v == L"sendto" || v == L"send to" ||
        v.find(L"share") != std::wstring::npos ||
        t.find(L"发送到") != std::wstring::npos ||
        t.find(L"发送给") != std::wstring::npos ||
        t.find(L"傳送到") != std::wstring::npos ||
        t == L"分享" || t == L"共用" || t.find(L"share") != std::wstring::npos)
        return CtxMenuCategory::Share;
    if (t.find(L"泛泰") != std::wstring::npos || t.find(L"快传") != std::wstring::npos)
        return CtxMenuCategory::Share;
    if (is_flyout && (t.find(L"qq") != std::wstring::npos ||
                      t.find(L"内网通") != std::wstring::npos))
        return CtxMenuCategory::Share;

    if (v.find(L"wallpaper") != std::wstring::npos ||
        t.find(L"桌面背景") != std::wstring::npos ||
        t.find(L"壁纸") != std::wstring::npos ||
        t.find(L"桌布") != std::wstring::npos ||
        t.find(L"wallpaper") != std::wstring::npos)
        return CtxMenuCategory::Wallpaper;

    if (v.find(L"rotate") != std::wstring::npos ||
        t.find(L"旋转") != std::wstring::npos ||
        t.find(L"旋轉") != std::wstring::npos ||
        t.find(L"rotate") != std::wstring::npos)
        return CtxMenuCategory::Rotate;

    if (v == L"link" || v == L"createlink" ||
        t.find(L"创建快捷方式") != std::wstring::npos ||
        t.find(L"建立捷徑") != std::wstring::npos ||
        t.find(L"create shortcut") != std::wstring::npos)
        return CtxMenuCategory::Shortcut;

    if (v == L"openas" || v == L"openwith" || v == L"__openwith" || v == L"open with" ||
        IsOpenWithPickerText(text) || IsOpenWithMruText(text))
        return CtxMenuCategory::OpenWith;

    if (t.find(L"以前的版本") != std::wstring::npos ||
        t.find(L"還原舊版") != std::wstring::npos ||
        t.find(L"previous version") != std::wstring::npos ||
        t.find(L"始终脱机") != std::wstring::npos ||
        t.find(L"脱机可用") != std::wstring::npos ||
        t.find(L"離線使用") != std::wstring::npos ||
        t.find(L"數位簽章") != std::wstring::npos ||
        t.find(L"相容性疑難排解") != std::wstring::npos ||
        t.find(L"我的最愛") != std::wstring::npos ||
        t.find(L"always available offline") != std::wstring::npos ||
        t.find(L"数字签名") != std::wstring::npos ||
        t.find(L"digital signature") != std::wstring::npos ||
        t.find(L"兼容性疑难") != std::wstring::npos ||
        t.find(L"troubleshoot compatibility") != std::wstring::npos ||
        t.find(L"收藏夹") != std::wstring::npos ||
        t.find(L"add to favorites") != std::wstring::npos ||
        t.find(L"添加到收藏") != std::wstring::npos ||
        v.find(L"previousversion") != std::wstring::npos ||
        v == L"offline" || v.find(L"signature") != std::wstring::npos)
        return CtxMenuCategory::SystemExtra;

    return CtxMenuCategory::Software;
}

} // namespace pulse::ipc
