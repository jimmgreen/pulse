// context_menu_fold.h — the folded context menu (#ctx-pin-plus).
//
// The first level keeps 打开 + the button strip, the rows placed on top and
// the tail (属性 / 撤销); everything else moves into one 「更多」 flyout with
// 「最近用过」, the Pulse / Windows / 软件与扩展 groups and 管理右键菜单….
// Every movable row carries a 📌 (trailing command kCtxPinCommandBase + slot)
// that toggles it between the first level and 「更多」 with the menu kept
// open; the change shows as a row state and takes effect at the next open,
// except that a row pinned from 「更多」 also joins the first level at once
// (FoldSession::here) - the level under the pointer never moves.
#pragma once
#include "context_menu_prefs.h"
#include "../ui/fluent_menu.h"
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pulse::app {

enum class FoldGroup : uint8_t { Pulse, Windows, Software };

// What the Explorer section knows about one of its top-level rows.
struct FoldShellInfo {
    std::wstring text;
    std::wstring node_key;
    FoldGroup group = FoldGroup::Software;
    bool open_with = false;
};

// Which Pulse item a row is (context_menu.cpp's BuiltinItemForMenuRow, set
// when that file is linked; test binaries without it fold rows by label).
using FoldBuiltinOfFn = BuiltinMenuItem (*)(const ui::FluentMenuItem&);
inline FoldBuiltinOfFn g_fold_builtin_of = nullptr;

constexpr int kCtxPinCommandBase = 0x7E000000;
constexpr int kCtxPinCommandLimit = 0x7E000400;
// A 📌 (or row popover) inside 「更多」 carries this bit on top of its slot.
constexpr int kCtxPinFromMore = 0x200;
inline bool IsCtxPinCommand(int command) {
    return command >= kCtxPinCommandBase && command < kCtxPinCommandLimit;
}
inline size_t CtxPinSlot(int command) {
    return static_cast<size_t>((command - kCtxPinCommandBase) & (kCtxPinFromMore - 1));
}
inline bool CtxPinFromMore(int command) {
    return ((command - kCtxPinCommandBase) & kCtxPinFromMore) != 0;
}

// Session tables the fold fills: pin slots and the row a command belongs to.
struct FoldSession {
    std::vector<std::wstring> pin_keys;     // slot -> row key
    std::vector<std::wstring> pin_texts;    // slot -> row label
    std::vector<std::wstring> pin_legacy_keys; // older title-based pins
    std::vector<std::wstring> pin_nodes;    // slot -> Explorer node key (may be empty)
    std::vector<FoldGroup> pin_groups;      // slot -> group
    std::vector<char> pin_open_with;        // slot -> Explorer's 打开方式
    std::unordered_map<int, std::wstring> command_keys;  // row/child command -> row key
    std::unordered_set<std::wstring> hidden_now;          // hidden while this menu is open
    std::unordered_set<std::wstring> here;                // pinned from 「更多」 while open: on the first level too
    int Slot(const std::wstring& key, const std::wstring& text, const std::wstring& node,
             FoldGroup group, bool open_with, const std::wstring& legacy_key);
};

struct FoldContext {
    const ContextMenuPrefs* layout = nullptr;  // placements as of the menu's open
    const ContextMenuPrefs* live = nullptr;    // current choices (row states)
    BuiltinMenuSurface surface = BuiltinMenuSurface::Item;
    std::vector<std::wstring> recent;           // 「最近用过」 snapshot (keys)
    std::function<int(const std::wstring&)> uses;  // 30-day use count
    bool pending = false;                       // answers still arriving
};

// The first-level/「更多」 decision for a row with no explicit choice.
bool FoldDefaultTop(const std::wstring& key, FoldGroup group, bool open_with, MenuLayout layout);
MenuPlacement FoldEffectivePlacement(const ContextMenuPrefs& prefs, const std::wstring& key,
                                     FoldGroup group, bool open_with, const std::wstring& legacy_key = {});

// `display`: base rows, then the Explorer rows from `shell_begin` on (no
// manage row yet). Returns the folded first level with the manage row in
// 「更多」, or last when nothing folds.
std::vector<ui::FluentMenuItem> FoldContextMenu(std::vector<ui::FluentMenuItem> display,
                                                size_t shell_begin,
                                                const std::vector<FoldShellInfo>& shell,
                                                const FoldContext& context, FoldSession& session);

// Windows' own entries vs software: static verbs and handlers Windows ships.
FoldGroup ShellRowGroup(const std::wstring& verb, const std::wstring& clsid, const std::wstring& source);

// "{x}" / "{n}" in a catalog string.
std::wstring FoldFormat(std::wstring text, const std::wstring& x, int n = -1);

} // namespace pulse::app
