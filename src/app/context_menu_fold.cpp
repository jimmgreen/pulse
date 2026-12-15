// context_menu_fold.cpp — see context_menu_fold.h.
#include "context_menu_fold.h"
#include "context_menu.h"  // command ids only
#include "../common/localization.h"
#include <algorithm>
#include <cwctype>

namespace pulse::app {

namespace l10n = pulse::l10n;

namespace {

constexpr const wchar_t* kGlyphMore = L"\xE712";
constexpr const wchar_t* kGlyphPin = L"\xE718";
constexpr const wchar_t* kGlyphUnpin = L"\xE77A";
constexpr const wchar_t* kGlyphPinned = L"\xE841";    // solid: 已固定
constexpr const wchar_t* kGlyphFrequent = L"\xE840";  // tinted: 常用 · N 次

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

// Rows 精简 keeps on the first level: the everyday ones, and the ones that
// only appear where they are the point (drives, cloud files, duplicates).
bool CompactTop(BuiltinMenuItem item) {
    switch (item) {
    case BuiltinMenuItem::OpenInNewTab:
    case BuiltinMenuItem::CopyPath:
    case BuiltinMenuItem::Tags:
    case BuiltinMenuItem::CopyToWindow:
    case BuiltinMenuItem::MoveToWindow:
    case BuiltinMenuItem::CopyToTarget:
    case BuiltinMenuItem::MoveToTarget:
    case BuiltinMenuItem::View:
    case BuiltinMenuItem::Sort:
    case BuiltinMenuItem::Group:
    case BuiltinMenuItem::Refresh:
    case BuiltinMenuItem::NewFolder:
    case BuiltinMenuItem::NewTemplates:
    case BuiltinMenuItem::Paste:
    case BuiltinMenuItem::EjectDrive:
    case BuiltinMenuItem::DisconnectDrive:
    case BuiltinMenuItem::UnlockDrive:
    case BuiltinMenuItem::MapNetworkDrive:
    case BuiltinMenuItem::ConnectServer:
    case BuiltinMenuItem::CloudKeep:
    case BuiltinMenuItem::CloudFree:
    case BuiltinMenuItem::DupKeepThis:
    case BuiltinMenuItem::DupReapplyRules:
    case BuiltinMenuItem::ForgetNetworkRecent:
    case BuiltinMenuItem::OpenPath:
    case BuiltinMenuItem::PinNetwork:
        return true;
    default:
        return false;
    }
}

BuiltinMenuItem BuiltinOfKey(const std::wstring& key) {
    if (key.size() < 3 || key[0] != L'b' || key[1] != L':') return BuiltinMenuItem::Count;
    const std::wstring_view name(key.data() + 2, key.size() - 2);
    for (int i = 0; i < kBuiltinMenuItemCount; ++i)
        if (BuiltinMenuKey(static_cast<BuiltinMenuItem>(i)) == name) return static_cast<BuiltinMenuItem>(i);
    return BuiltinMenuItem::Count;
}

bool IsTail(BuiltinMenuItem item) {
    return item == BuiltinMenuItem::Properties || item == BuiltinMenuItem::FolderProperties ||
           item == BuiltinMenuItem::Undo;
}

bool IsFixedRow(const ui::FluentMenuItem& row) {
    if (row.command == CmdOpen) return true;
    return std::any_of(row.quick_swatches.begin(), row.quick_swatches.end(),
                       [](const ui::FluentMenuSwatch& s) { return s.command == CmdCut; });
}

// Explorer's "在终端中打开" next to Pulse's own 终端 row: one is enough.
bool IsTerminalDuplicate(const std::wstring& lower_text) {
    static const wchar_t* const kNames[] = {
        L"在终端中打开", L"在终端中打开(t)", L"open in terminal", L"在終端機中開啟", L"在终端中打开(&t)",
    };
    for (const auto* name : kNames) if (lower_text == name) return true;
    return false;
}

void CollectCommands(const ui::FluentMenuItem& row, const std::wstring& key, FoldSession& session) {
    if (row.command) session.command_keys[row.command] = key;
    for (const auto& swatch : row.quick_swatches) if (swatch.command) session.command_keys[swatch.command] = key;
    for (const auto& child : row.children) CollectCommands(child, key, session);
}

struct Row {
    ui::FluentMenuItem item;
    enum Kind { Fixed, Tail, Foldable } kind = Foldable;
    std::wstring key;
    std::wstring node;
    std::wstring legacy_key;
    FoldGroup group = FoldGroup::Pulse;
    bool open_with = false;
};

ui::FluentMenuItem Heading(const std::wstring& text) {
    ui::FluentMenuItem h;
    h.heading = true;
    h.text = text;
    h.enabled = true;
    return h;
}

} // namespace

int FoldSession::Slot(const std::wstring& key, const std::wstring& text, const std::wstring& node,
                      FoldGroup group, bool open_with, const std::wstring& legacy_key) {
    const auto it = std::find(pin_keys.begin(), pin_keys.end(), key);
    if (it != pin_keys.end()) return static_cast<int>(it - pin_keys.begin());
    if (pin_keys.size() >= static_cast<size_t>(kCtxPinFromMore)) return -1;
    pin_keys.push_back(key);
    pin_texts.push_back(text);
    pin_legacy_keys.push_back(legacy_key);
    pin_nodes.push_back(node);
    pin_groups.push_back(group);
    pin_open_with.push_back(open_with ? 1 : 0);
    return static_cast<int>(pin_keys.size() - 1);
}

std::wstring FoldFormat(std::wstring text, const std::wstring& x, int n) {
    if (const size_t at = text.find(L"{x}"); at != std::wstring::npos) text.replace(at, 3, x);
    if (const size_t at = text.find(L"{n}"); at != std::wstring::npos && n >= 0) text.replace(at, 3, std::to_wstring(n));
    return text;
}

FoldGroup ShellRowGroup(const std::wstring& verb, const std::wstring& clsid, const std::wstring& source) {
    static const wchar_t* const kWindowsVerbs[] = {
        L"open", L"openas", L"edit", L"print", L"printto", L"runas", L"runasuser", L"find", L"explore",
        L"opennewwindow", L"opennewprocess", L"opennewtab", L"pintohome", L"pintostartscreen",
        L"properties", L"sendto", L"share", L"windows.share", L"windows.modernshare", L"link",
        L"mount", L"burn", L"eject", L"format", L"setdesktopwallpaper", L"rotate90", L"rotate270",
        L"play", L"enqueue", L"cast", L"preview", L"restore", L"opencontaining", L"copyaspath",
        L"removeproperties", L"cmd", L"powershell", L"pintostartmenu", L"unpinfromhome",
    };
    static const wchar_t* const kWindowsHandlers[] = {
        L"{7ba4c740-9e81-11cf-99d3-00aa004ae837}", // 发送到
        L"{e2bf9676-5f8f-435c-97eb-11607a5bedf7}", // 共享
        L"{09a47860-11b0-4da5-afa5-26d86198a780}", // Microsoft Defender
        L"{f81e9010-6ea4-11ce-a7ff-00aa003ca9f6}", // 授予访问权限
        L"{596ab062-b4d2-4215-9f74-e9109b0a8153}", // 以前的版本
        L"{3dad6c5d-2167-4cae-9914-f99e41c12cfa}", // 包含到库中
        L"{09799afb-ad67-11d1-abcd-00c04fc30936}", // 打开方式
        L"{470c0ebd-5d73-4d58-9ced-e91e22e23282}", // 固定到"开始"
        L"{a470f8cf-a1e8-4f65-8335-227475aa5c46}", // 加密
        L"{f3d06e7c-1e45-4a26-847e-f9fcdee59be0}", // 复制为路径
        L"{b8cdcb65-b1bf-4b42-9428-1dfdb7ee92af}", // 压缩(zipped)文件夹
        L"{90aa3a4e-1cba-4233-b8bb-535773d48449}", // 固定到任务栏
        L"{d969a300-e7ff-11d0-a93b-00a0c90f2719}", // 新建
        L"{1d27f844-3a1f-4410-85ac-14651078412d}", // 共享 (modern)
        L"{9f156763-7844-4dc4-b2b1-901f640f5155}", // 在终端中打开
        L"{e82a2d71-5b2f-43a0-97b8-81be15854de8}", // Windows 照片
    };
    const std::wstring v = Lower(verb);
    const std::wstring c = Lower(clsid);
    if (!c.empty()) {
        for (const auto* id : kWindowsHandlers) if (c == id) return FoldGroup::Windows;
        return FoldGroup::Software;
    }
    if (source.rfind(L"synthetic:", 0) == 0) return FoldGroup::Software;
    for (const auto* name : kWindowsVerbs) if (v == name) return FoldGroup::Windows;
    return v.empty() ? FoldGroup::Windows : FoldGroup::Software;
}

bool FoldDefaultTop(const std::wstring& key, FoldGroup group, bool open_with, MenuLayout layout) {
    if (layout == MenuLayout::Full) return true;
    if (open_with) return true;
    if (layout == MenuLayout::Standard) return group == FoldGroup::Pulse;
    const BuiltinMenuItem item = BuiltinOfKey(key);
    return item != BuiltinMenuItem::Count && CompactTop(item);
}

MenuPlacement FoldEffectivePlacement(const ContextMenuPrefs& prefs, const std::wstring& key,
                                     FoldGroup group, bool open_with, const std::wstring& legacy_key) {
    const MenuPlacement explicit_place = prefs.RowPlacement(key);
    if (explicit_place != MenuPlacement::Default) return explicit_place;
    if (!legacy_key.empty()) {
        const auto previous = prefs.RowPlacement(legacy_key);
        if (previous != MenuPlacement::Default) return previous;
    }
    return FoldDefaultTop(key, group, open_with, prefs.menu_layout) ? MenuPlacement::Top : MenuPlacement::More;
}

std::vector<ui::FluentMenuItem> FoldContextMenu(std::vector<ui::FluentMenuItem> display,
                                                size_t shell_begin,
                                                const std::vector<FoldShellInfo>& shell,
                                                const FoldContext& context, FoldSession& session) {
    const ContextMenuPrefs& layout = *context.layout;
    const ContextMenuPrefs& live = context.live ? *context.live : layout;
    session.command_keys.clear();

    std::unordered_map<std::wstring, const FoldShellInfo*> shell_by_text;
    for (const auto& info : shell) shell_by_text.emplace(Lower(info.text), &info);
    bool has_pulse_terminal = false;
    for (size_t i = 0; i < display.size() && i < shell_begin; ++i)
        if (display[i].command == CmdOpenTerminal) has_pulse_terminal = true;

    std::vector<Row> rows;
    rows.reserve(display.size());
    bool fixed_zone = true;
    for (size_t i = 0; i < display.size(); ++i) {
        Row row;
        row.item = std::move(display[i]);
        const std::wstring lower = Lower(row.item.text);
        if (i >= shell_begin) {
            if (has_pulse_terminal && IsTerminalDuplicate(lower)) {
                if (row.item.separator_after && !rows.empty()) rows.back().item.separator_after = true;
                continue;  // merged into Pulse's 终端
            }
            const auto found = shell_by_text.find(lower);
            const FoldShellInfo* info = found == shell_by_text.end() ? nullptr : found->second;
            row.group = info ? info->group : FoldGroup::Software;
            row.open_with = info && info->open_with;
            row.node = info ? info->node_key : std::wstring{};
            row.key = L"s:" + lower;
            fixed_zone = false;
        } else if (fixed_zone && IsFixedRow(row.item)) {
            row.kind = Row::Fixed;
        } else {
            fixed_zone = false;
            const BuiltinMenuItem builtin = g_fold_builtin_of ? g_fold_builtin_of(row.item) : BuiltinMenuItem::Count;
            if (builtin != BuiltinMenuItem::Count) {
                row.kind = IsTail(builtin) ? Row::Tail : Row::Foldable;
                row.key = L"b:" + std::wstring(BuiltinMenuKey(builtin));
                row.group = FoldGroup::Pulse;
            } else if (row.item.text.empty()) {
                row.kind = Row::Fixed;  // nothing to name it by: leave it where it is
            } else {
                const bool software = row.item.placement_key.starts_with(L"native:") ||
                    row.item.placement_key.starts_with(L"native-group:") || row.item.group_tint ||
                    (row.item.icon && row.item.glyph.empty());
                row.group = software ? FoldGroup::Software : FoldGroup::Pulse;
                row.key = (software ? L"x:" : L"p:") + lower;
            }
        }
        if (row.kind == Row::Foldable && !row.item.placement_key.empty()) {
            row.legacy_key = std::move(row.key);
            row.key = row.item.placement_key;
        }
        if (row.kind != Row::Fixed) CollectCommands(row.item, row.key, session);
        rows.push_back(std::move(row));
    }
    std::unordered_map<std::wstring, size_t> aliases;
    for (const auto& row : rows) if (row.kind == Row::Foldable)
        ++aliases[row.legacy_key.empty() ? row.key : row.legacy_key];
    for (auto& row : rows) if (!row.legacy_key.empty() && aliases[row.legacy_key] != 1) row.legacy_key.clear();

    // The opening layout freezes automatic moves. Explicit unpins update
    // that shape; a row pinned from 「更多」 also stays in its flyout so
    // the action does not move the row out from under the pointer.
    std::vector<size_t> top, more, tail;
    for (size_t i = 0; i < rows.size(); ++i) {
        Row& row = rows[i];
        if (row.kind == Row::Fixed) { top.push_back(i); continue; }
        if (row.kind == Row::Tail) { tail.push_back(i); continue; }
        const MenuPlacement placement = FoldEffectivePlacement(layout, row.key, row.group, row.open_with, row.legacy_key);
        if (placement == MenuPlacement::Hidden && !session.hidden_now.contains(row.key)) continue;
        if (placement != MenuPlacement::More) { top.push_back(i); continue; }
        more.push_back(i);
        if (session.here.contains(row.key) && !session.hidden_now.contains(row.key)) top.push_back(i);
    }

    // Native inline groups arrive as a caption followed by contiguous members.
    // The package-scoped caption key identifies the block independently of its label.
    std::vector<bool> native_block(rows.size(), false), grouped_top(rows.size(), false);
    std::vector<bool> grouped_more_end(rows.size(), false);
    for (size_t begin = 0; begin < rows.size(); ++begin) {
        const auto& caption = rows[begin].item;
        if (!caption.heading || !caption.group_start || caption.group_end ||
            !caption.placement_key.starts_with(L"native-caption:")) continue;
        size_t end = begin + 1;
        while (end < rows.size() && rows[end].item.group_tint && !rows[end].item.group_start &&
               !rows[end].item.group_end) ++end;
        if (end == rows.size() || !rows[end].item.group_tint || rows[end].item.group_start ||
            !rows[end].item.group_end) continue;
        bool any = false, all_top = true;
        std::vector<size_t> remaining;
        for (size_t i = begin + 1; i <= end; ++i) {
            const auto& row = rows[i];
            const auto place = FoldEffectivePlacement(live, row.key, row.group, row.open_with, row.legacy_key);
            if (place == MenuPlacement::Hidden) continue;
            if (row.item.enabled && (row.item.command || !row.item.children.empty())) {
                any = true;
                all_top &= place == MenuPlacement::Top;
            }
            if (place != MenuPlacement::Top) remaining.push_back(i);
        }
        // No duplicate commands in More; the block, not the section heading,
        // moves. Partial pins stay ordinary non-gradient rows on the root.
        const auto in_span = [=](size_t i) { return i >= begin && i <= end; };
        std::erase_if(top, in_span);
        std::erase_if(more, in_span);
        const bool promote = any && all_top;
        if (promote) {
            top.push_back(begin);
            grouped_top[begin] = true;
        } else if (!remaining.empty()) {
            more.push_back(begin);
            more.insert(more.end(), remaining.begin(), remaining.end());
            grouped_more_end[remaining.back()] = true;
        }
        for (size_t i = begin; i <= end; ++i) {
            native_block[i] = true;
            if (i == begin) continue;
            const auto& row = rows[i];
            const auto place = FoldEffectivePlacement(live, row.key, row.group, row.open_with, row.legacy_key);
            if (place == MenuPlacement::Top || (promote && place != MenuPlacement::Hidden)) {
                top.push_back(i);
                grouped_top[i] = promote;
            }
        }
        if (promote) {
            for (size_t i = begin + 1; i <= end; ++i) rows[i].item.group_end = false;
            rows[top.back()].item.group_end = true;
        }
        begin = end;
    }
    std::sort(top.begin(), top.end());
    std::sort(more.begin(), more.end());
    // One 📌 per row key (标签's swatch strip and 标签… share one; the strip
    // owns its row's width, so the pin goes to the next row of the key).
    const auto decorate = [&](Row& row, bool in_more, std::unordered_set<std::wstring>& pinned) {
        ui::FluentMenuItem& item = row.item;
        if (item.heading) return; // keep the extension header's own gear
        item.detail_inline = true;
        // Room for the longest state this row can show while open, so a pin
        // toggle never ellipsizes it next to a shortcut.
        for (const std::wstring& state : {l10n::Get(l10n::StringId::CtxMenuStatePinned),
                                          l10n::Get(l10n::StringId::CtxMenuStateMore),
                                          l10n::Get(l10n::StringId::CtxMenuStateHidden),
                                          FoldFormat(l10n::Get(l10n::StringId::CtxMenuStateFrequent), L"", 99)})
            if (state.size() > item.detail_reserve.size()) item.detail_reserve = state;
        if (pinned.contains(row.key)) return;
        const int slot = session.Slot(row.key, item.text, row.node, row.group, row.open_with, row.legacy_key);
        if (slot < 0) return;
        const int command = kCtxPinCommandBase + slot + (in_more ? kCtxPinFromMore : 0);
        item.context_command = command;
        if (!item.quick_swatches.empty()) return;
        pinned.insert(row.key);
        const MenuPlacement now = FoldEffectivePlacement(live, row.key, row.group, row.open_with, row.legacy_key);
        const int uses = context.uses ? context.uses(row.key) : 0;
        item.trailing_command = command;
        item.trailing_glyph = in_more ? kGlyphPin : kGlyphUnpin;
        item.trailing_glyph_always = in_more;
        if (session.hidden_now.contains(row.key)) {
            item.secondary = true;
            item.detail = l10n::Get(l10n::StringId::CtxMenuStateHidden);
            item.trailing_command = 0;
            item.trailing_glyph.clear();
        } else if (in_more && now == MenuPlacement::Top) {
            item.detail = l10n::Get(l10n::StringId::CtxMenuStatePinned);
            item.trailing_glyph = kGlyphPinned;
            item.trailing_lit = true;
        } else if (!in_more && now != MenuPlacement::Top) {
            item.secondary = true;
            item.detail = l10n::Get(l10n::StringId::CtxMenuStateMore);
            item.trailing_glyph = kGlyphPin;
            item.trailing_glyph_always = true;
        } else if (in_more && uses >= 3) {
            item.detail = FoldFormat(l10n::Get(l10n::StringId::CtxMenuStateFrequent), L"", uses);
            item.trailing_glyph = kGlyphFrequent;
            item.trailing_lit = true;
        }
    };

    std::vector<ui::FluentMenuItem> out;
    out.reserve(top.size() + tail.size() + 2);
    std::unordered_set<std::wstring> keyed;
    const auto push_top = [&](size_t index) {
        Row row = rows[index];  // a row pinned from 「更多」 is decorated there too
        if (row.kind == Row::Foldable) decorate(row, false, keyed);
        if (native_block[index] && !grouped_top[index])
            row.item.group_tint = row.item.group_start = row.item.group_end = false;
        out.push_back(std::move(row.item));
    };

    ui::FluentMenuItem manage;
    manage.command = CmdSettingsContextMenu;
    manage.placement_key = L"pulse:context-settings";
    manage.text = l10n::Get(l10n::StringId::ManageContext);
    manage.glyph = L"\xE713";

    if (more.empty()) {
        // Nothing folds (完整, or every row pinned): the menu as before.
        for (size_t i = 0; i < rows.size(); ++i) {
            if (native_block[i] && !std::binary_search(top.begin(), top.end(), i)) continue;
            if (!native_block[i] && rows[i].kind == Row::Foldable &&
                FoldEffectivePlacement(layout, rows[i].key, rows[i].group, rows[i].open_with, rows[i].legacy_key) == MenuPlacement::Hidden &&
                !session.hidden_now.contains(rows[i].key)) {
                if (rows[i].item.separator_after && !out.empty()) out.back().separator_after = true;
                continue;
            }
            push_top(i);
        }
        if (!out.empty()) out.back().separator_after = true;
        out.push_back(std::move(manage));
        return out;
    }

    // First level: fixed and top rows in their order; a row's group separator
    // passes to the row before it when the row folds away.
    std::vector<bool> keep(rows.size(), false);
    for (size_t i : top) keep[i] = true;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (keep[i]) { push_top(i); continue; }
        if (rows[i].item.separator_after && !out.empty()) out.back().separator_after = true;
    }

    // 「更多」.
    ui::FluentMenuItem more_row;
    more_row.text = l10n::Get(l10n::StringId::CtxMenuMore);
    more_row.placement_key = L"pulse:context-more";
    more_row.glyph = kGlyphMore;
    more_row.instant_flyout = true;
    std::unordered_set<std::wstring> more_keys;
    for (size_t i : more) more_keys.insert(rows[i].key);
    // What 「更多」 holds as chosen now: a row pinned from it while open no
    // longer counts (until it is unpinned again, on either level).
    size_t folded = 0;
    std::unordered_set<std::wstring> counted;
    for (size_t i : more) {
        const Row& row = rows[i];
        if (!counted.insert(row.key).second) continue;
        const bool pinned_here = session.here.contains(row.key) &&
            FoldEffectivePlacement(live, row.key, row.group, row.open_with, row.legacy_key) == MenuPlacement::Top;
        folded += pinned_here || row.item.heading ? 0 : 1;
    }
    more_row.shortcut = std::to_wstring(folded) + (context.pending ? L" \x2026" : L"");

    std::vector<ui::FluentMenuItem>& children = more_row.children;
    std::unordered_set<std::wstring> in_recent;
    std::unordered_set<std::wstring> more_seen;
    // 「最近用过」: up to three, frozen at the open, not repeated below.
    for (const auto& key : context.recent) {
        if (in_recent.size() >= 3) break;
        if (!more_keys.contains(key) || in_recent.contains(key)) continue;
        bool first = true;
        std::unordered_set<std::wstring> recent_pinned;
        for (size_t i : more) {
            if (rows[i].key != key || native_block[i]) continue;
            if (in_recent.empty() && first) children.push_back(Heading(l10n::Get(l10n::StringId::CtxMenuRecent)));
            Row copy = rows[i];
            decorate(copy, true, recent_pinned);
            children.push_back(std::move(copy.item));
            children.back().separator_after = false;
            first = false;
        }
        if (!first) in_recent.insert(key);
    }
    struct Section { FoldGroup group; std::wstring title; };
    const Section sections[] = {
        { FoldGroup::Pulse, L"Pulse" },
        { FoldGroup::Windows, L"Windows" },
        { FoldGroup::Software, l10n::Get(l10n::StringId::CtxMenuGroupSoftware) },
    };
    for (const auto& section : sections) {
        bool started = false;
        for (size_t i : more) {
            Row& row = rows[i];
            if (row.group != section.group || in_recent.contains(row.key)) continue;
            if (!started) {
                if (!children.empty()) children.back().separator_after = true;
                children.push_back(Heading(section.title));
                started = true;
            }
            decorate(row, true, more_seen);
            if (native_block[i]) row.item.group_end = grouped_more_end[i];
            else row.item.separator_after = false;
            children.push_back(row.item);
        }
    }
    if (!children.empty()) children.back().separator_after = true;
    ui::FluentMenuItem hint;
    hint.text = l10n::Get(l10n::StringId::CtxMenuMoreHint);
    hint.enabled = false;
    hint.secondary = true;
    children.push_back(std::move(hint));
    manage.detail = FoldFormat(l10n::Get(l10n::StringId::CtxMenuHiddenCount), L"",
                               static_cast<int>(live.HiddenMenuRowCount()));
    manage.detail_inline = true;
    children.push_back(manage);

    if (!out.empty()) out.back().separator_after = true;
    more_row.separator_after = !tail.empty();
    out.push_back(std::move(more_row));
    for (size_t k = 0; k < tail.size(); ++k) {
        out.push_back(rows[tail[k]].item);
        out.back().separator_after = false;
    }
    return out;
}

} // namespace pulse::app
