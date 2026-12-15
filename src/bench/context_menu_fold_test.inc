// context_menu_fold_test.inc - the folded menu's 📌 while the menu is open
// (#ctx-pin-plus): a row pinned from 「更多」 joins the first level at once
// and leaves it immediately when unpinned at either level; 「更多」's count follows.

#include "../app/context_menu_fold.h"
#include "../app/menu_usage.h"
#include "../common/localization.h"

namespace {

const pulse::ui::FluentMenuItem* FoldMoreRow(const std::vector<pulse::ui::FluentMenuItem>& rows) {
    for (const auto& row : rows)
        if (row.instant_flyout && !row.children.empty()) return &row;
    return nullptr;
}

std::wstring FoldMoreCount(const std::vector<pulse::ui::FluentMenuItem>& rows) {
    const auto* more = FoldMoreRow(rows);
    return more ? more->shortcut : L"-";
}

const pulse::ui::FluentMenuItem* FoldChild(const pulse::ui::FluentMenuItem* more, const wchar_t* text) {
    if (!more) return nullptr;
    for (const auto& child : more->children)
        if (child.text == text) return &child;
    return nullptr;
}

pulse::ui::FluentMenuItem FoldBase(int command, const wchar_t* text, bool separator = false) {
    pulse::ui::FluentMenuItem row = MenuRow(command, text, separator);
    row.glyph = L"\xE8C8";  // a Pulse row: folded by its label in this binary
    return row;
}

} // namespace

int ContextMenuFoldTests() {
    using namespace pulse;
    using app::CtxPinFromMore;
    using app::CtxPinSlot;
    const int base = app::kCtxPinCommandBase;
    Check(CtxPinSlot(base + 5) == 5 && !CtxPinFromMore(base + 5) &&
          CtxPinSlot(base + 5 + app::kCtxPinFromMore) == 5 && CtxPinFromMore(base + 5 + app::kCtxPinFromMore) &&
          app::IsCtxPinCommand(base + 5 + app::kCtxPinFromMore),
          "fold: a 📌 inside 「更多」 carries its slot plus the from-更多 bit");

    {
        app::ContextMenuPrefs group_prefs;
        group_prefs.persist = false;
        group_prefs.menu_layout = app::MenuLayout::Compact;
        app::ContextMenuController group_controller;
        bool changed = false, top = false;
        std::wstring label;
        ui::FluentMenuItem caption;
        caption.text = L"7-Zip";
        caption.placement_key = L"native-caption:5:zip-a7-Zip";
        caption.heading = caption.group_start = caption.group_tint = true;
        caption.trailing_command = 701;
        auto zip = FoldBase(7011, L"Quick Zip", true);
        zip.placement_key = L"native:zip-a:quick";
        zip.group_tint = true;
        zip.detail = L"Creates a Zip archive";
        auto add = FoldBase(0, L"Add to archive");
        add.placement_key = L"native:zip-a:add";
        add.group_tint = add.group_end = true;
        add.children = {FoldBase(7012, L"Open archive options")};
        auto other_caption = caption;
        other_caption.placement_key = L"native-caption:5:zip-b7-Zip";
        auto other = FoldBase(7020, L"Unrelated command");
        other.placement_key = L"native:zip-b:unrelated";
        other.group_tint = other.group_end = true;
        const std::vector rows{caption, zip, add, other_caption, other};
        group_controller.OpenMenu(rows);
        auto view = group_controller.BuildOpenDisplay(group_prefs, rows, changed);
        const auto toggle = [&](int cmd) {
            if (!cmd || !group_controller.TogglePin(group_prefs, cmd, label, top)) return false;
            view = group_controller.ReconcileDisplay(group_prefs, changed, 1000, true, true);
            group_controller.CommitDisplay(view);
            return true;
        };
        const auto* child = FoldChild(FoldMoreRow(view), L"Quick Zip");
        Check(child && toggle(child->trailing_command), "native group: pin first inline plugin command");
        int quick = RowIndex(view, L"Quick Zip");
        Check(quick >= 0 && !view[quick].group_tint && RowIndex(view, L"7-Zip") < 0 &&
            !FoldChild(FoldMoreRow(view), L"Quick Zip"), "native group: partial pin is a single unstyled root row");
        child = FoldChild(FoldMoreRow(view), L"Add to archive");
        Check(child && toggle(child->trailing_command), "native group: pin last command via More");
        int at = RowIndex(view, L"7-Zip");
        Check(at >= 0 && size_t(at + 2) < view.size() && view[at].group_start && view[at].trailing_command == 701 &&
            view[at+1].text == L"Quick Zip" && view[at+1].group_tint && view[at+1].separator_after &&
            view[at+1].detail == L"Creates a Zip archive" && view[at+2].group_end &&
            view[at+2].children.size() == 1 && view[at+2].children[0].command == 7012 &&
            FoldChild(FoldMoreRow(view), L"Unrelated command") && !FoldChild(FoldMoreRow(view), L"Add to archive"),
            "native group: ordered full tinted block retains gear, detail, separator and child tree; namesakes stay separate");
        group_controller.OpenMenu(rows);
        view = group_controller.BuildOpenDisplay(group_prefs, rows, changed);
        Check(RowIndex(view, L"7-Zip") >= 0, "native group: reopened menu restores the composite from row preferences");
        const int add_at = RowIndex(view, L"Add to archive");
        Check(add_at >= 0 && toggle(view[add_at].trailing_command), "native group: unpin after reopening");
        quick = RowIndex(view, L"Quick Zip");
        child = FoldChild(FoldMoreRow(view), L"Add to archive");
        Check(RowIndex(view, L"7-Zip") < 0 && quick >= 0 && !view[quick].group_tint &&
            child && child->group_tint && child->group_end,
            "native group: unpin dismantles the root block and returns only the unpinned row");
    }
    app::ContextMenuPrefs prefs;
    prefs.persist = false;
    prefs.menu_layout = app::MenuLayout::Compact;
    prefs.SetRowPlacement(L"p:alpha", app::MenuPlacement::Top);
    app::ContextMenuController controller;
    bool changed = false;
    const std::vector<ui::FluentMenuItem> base_rows{
        FoldBase(11, L"Alpha"), FoldBase(12, L"Beta", true), FoldBase(13, L"Gamma")};
    controller.OpenMenu(base_rows);
    const auto open = controller.BuildOpenDisplay(prefs, controller.base_items(), changed);
    const auto* more = FoldMoreRow(open);
    const auto* beta = FoldChild(more, L"Beta");
    Check(RowIndex(open, L"Alpha") == 0 && RowIndex(open, L"Beta") < 0 && more && more->shortcut == L"2" &&
          beta && CtxPinFromMore(beta->trailing_command),
          "fold: Beta and Gamma open in 「更多」 (2) and their 📌 is marked from 「更多」");
    if (!beta) return failures;

    std::wstring text;
    bool top = false;
    Check(controller.TogglePin(prefs, beta->trailing_command, text, top) && top && text == L"Beta",
          "fold: pinning Beta from 「更多」 puts it on the first level");
    const auto pinned = controller.ReconcileDisplay(prefs, changed, 1000);
    // 「更多」's own state and count come from the fresh fold: this binary has
    // no string resources, so the label-less 「更多」 row is not re-matched
    // onto the shown one (ReconcileCtxDisplay pairs rows by label).
    const auto fresh = controller.BuildDisplay(prefs, controller.base_items(), changed);
    const auto* pinned_more = FoldMoreRow(fresh);
    const auto* pinned_child = FoldChild(pinned_more, L"Beta");
    const int at = RowIndex(pinned, L"Beta");
    Check(at == 1 && RowIndex(pinned, L"Alpha") == 0 && pinned.size() == open.size() + 1,
          "fold: the pinned row joins the first level at once, in its own place");
    Check(at == 1 && !pinned[0].separator_after && pinned[1].separator_after && pinned[1].detail.empty() &&
          !CtxPinFromMore(pinned[1].trailing_command),
          "fold: it takes its own group separator and a first-level 📌");
    Check(pinned_more && pinned_more->shortcut == L"1" && pinned_child && pinned_child->trailing_lit &&
          pinned_child->detail == l10n::Get(l10n::StringId::CtxMenuStatePinned),
          "fold: 「更多」 keeps the row in place, marked pinned, and counts one less");
    controller.CommitDisplay(pinned);

    // The root pin now returns the row immediately, in the same menu.
    if (at == 1) {
        Check(controller.TogglePin(prefs, pinned[1].trailing_command, text, top) && !top,
              "fold: unpinning the row on the first level");
        const auto parked = controller.ReconcileDisplay(prefs, changed, 1000);
        const auto* returned = FoldChild(FoldMoreRow(parked), L"Beta");
        Check(RowIndex(parked, L"Beta") < 0 && parked.size() == open.size() &&
              returned && !returned->trailing_lit && FoldMoreCount(parked) == L"2",
              "fold: unpinning immediately returns the row and restores the More count");
        controller.CommitDisplay(parked);
        Check(returned && controller.TogglePin(prefs, returned->trailing_command, text, top) && top,
              "fold: pinning again from More works without reopening");
        const auto repinned = controller.ReconcileDisplay(prefs, changed, 1000);
        Check(RowIndex(repinned, L"Beta") == 1 &&
              FoldMoreCount(controller.BuildDisplay(prefs, controller.base_items(), changed)) == L"1",
              "fold: pinned again, 「更多」 counts one less");
        controller.CommitDisplay(repinned);
    }

    // Unpinned inside 「更多」: it leaves the first level again.
    const auto again_fresh = controller.BuildDisplay(prefs, controller.base_items(), changed);
    const auto* again = FoldChild(FoldMoreRow(again_fresh), L"Beta");
    Check(again && controller.TogglePin(prefs, again->trailing_command, text, top) && !top,
          "fold: unpinning Beta inside 「更多」");
    const auto left = controller.ReconcileDisplay(prefs, changed, 1000);
    Check(RowIndex(left, L"Beta") < 0 && left.size() == open.size() && left[0].separator_after &&
          FoldMoreCount(controller.BuildDisplay(prefs, controller.base_items(), changed)) == L"2",
          "fold: it leaves the first level, the separator goes back and the count is restored");
    controller.CommitDisplay(left);

    // A row already pinned before opening has no entry in the session's
    // promoted set. In Full mode its first unpin must also create More now.
    {
        app::ContextMenuPrefs full; full.persist = false; full.menu_layout = app::MenuLayout::Full;
        app::ContextMenuController first;
        first.OpenMenu(base_rows);
        const auto shown = first.BuildOpenDisplay(full, first.base_items(), changed);
        const int at_root = RowIndex(shown, L"Alpha");
        Check(at_root >= 0 && !FoldMoreRow(shown) &&
              first.TogglePin(full, shown[at_root].context_command, text, top) && !top,
              "fold: can unpin an existing root row even when More is absent");
        const auto demoted = first.ReconcileDisplay(full, changed, 1000, false);
        Check(RowIndex(demoted, L"Alpha") < 0 && RowIndex(demoted, L"Beta") >= 0 &&
              FoldChild(FoldMoreRow(demoted), L"Alpha") && FoldMoreCount(demoted) == L"1",
              "fold: first unpin creates More without waiting for late providers");
        first.CommitDisplay(demoted);
        const auto* child = FoldChild(FoldMoreRow(demoted), L"Alpha");
        Check(child && first.TogglePin(full, child->context_command, text, top) && top &&
              RowIndex(first.ReconcileDisplay(full, changed, 1000, false), L"Alpha") == 0,
              "fold: pinning a first-position item back does not need a preceding row or late growth");
    }

    // Hidden from 「更多」 after pinning there: it leaves the first level too.
    const auto left_fresh = controller.BuildDisplay(prefs, controller.base_items(), changed);
    const auto* hide_me = FoldChild(FoldMoreRow(left_fresh), L"Gamma");
    if (hide_me) {
        controller.TogglePin(prefs, hide_me->trailing_command, text, top);
        const auto with_gamma = controller.ReconcileDisplay(prefs, changed, 1000);
        controller.CommitDisplay(with_gamma);
        const auto with_gamma_fresh = controller.BuildDisplay(prefs, controller.base_items(), changed);
        const auto* gamma = FoldChild(FoldMoreRow(with_gamma_fresh), L"Gamma");
        Check(RowIndex(with_gamma, L"Gamma") >= 0 && gamma && controller.HidePinRow(prefs, gamma->trailing_command, text),
              "fold: Gamma pinned from 「更多」, then hidden there");
        const auto hidden = controller.ReconcileDisplay(prefs, changed, 1000);
        Check(RowIndex(hidden, L"Gamma") < 0, "fold: a row hidden in 「更多」 leaves the first level");
    }
    controller.CloseMenu();

    // The next open starts from the saved choices only.
    controller.OpenMenu(base_rows);
    const auto next = controller.BuildOpenDisplay(prefs, controller.base_items(), changed);
    Check(RowIndex(next, L"Beta") < 0 && FoldChild(FoldMoreRow(next), L"Beta"),
          "fold: the next open has Beta back in 「更多」 and nothing pinned from before");
    controller.CloseMenu();

    // A vendor header is pinned as a whole; don't flatten the deck or lose
    // either the current child command IDs or the placement on the next open.
    auto vendor = FoldBase(0, L"WinRAR");
    vendor.children = {FoldBase(8517, L"Add to archive"), FoldBase(8518, L"Extract here")};
    controller.OpenMenu({base_rows.front(), vendor});
    const auto vendor_open = controller.BuildOpenDisplay(prefs, controller.base_items(), changed);
    const auto* vendor_more = FoldChild(FoldMoreRow(vendor_open), L"WinRAR");
    const bool vendor_pin = vendor_more && controller.TogglePin(prefs, vendor_more->trailing_command, text, top) && top;
    const auto promoted = controller.ReconcileDisplay(prefs, changed, 1000);
    const int vendor_row = RowIndex(promoted, L"WinRAR");
    Check(vendor_pin && vendor_row >= 0 && promoted[vendor_row].children.size() == 2 &&
          promoted[vendor_row].children[0].command == 8517 && promoted[vendor_row].children[1].command == 8518,
          "fold: pinning WinRAR promotes the whole submenu with exact child commands");
    controller.CloseMenu();
    controller.OpenMenu({base_rows.front(), vendor});
    const auto vendor_reopen = controller.BuildOpenDisplay(prefs, controller.base_items(), changed);
    Check(RowIndex(vendor_reopen, L"WinRAR") >= 0, "fold: pinned submenu also stays in the first layer on reopen");
    controller.CloseMenu();

    // A compression command's token, translated title, and output hint can
    // all change when rebuilding a menu for another selection.
    app::ContextMenuPrefs compression_prefs;
    compression_prefs.persist = false;
    compression_prefs.SetRowPlacement(L"p:alpha", app::MenuPlacement::Top);
    auto quick = FoldBase(99001, L"Quick compress to 7z");
    quick.placement_key = L"native:pulse.7zip:quick-compress";
    quick.detail = L"Save as first.7z";
    controller.OpenMenu({base_rows.front(), quick});
    const auto quick_open = controller.BuildOpenDisplay(compression_prefs, controller.base_items(), changed);
    const auto* quick_child = FoldChild(FoldMoreRow(quick_open), quick.text.c_str());
    Check(quick_child && controller.TogglePin(compression_prefs, quick_child->trailing_command, text, top) && top,
          "fold: quick compress pins by plugin command identity");
    controller.CloseMenu();
    app::ContextMenuPrefs reloaded_compression;
    reloaded_compression.persist = false;
    reloaded_compression.FromJson(compression_prefs.ToJson());
    quick.command = 99002;
    quick.text = L"Quick compress to zip";
    quick.detail = L"Save as second.zip";
    controller.OpenMenu({base_rows.front(), quick});
    const auto quick_again = controller.BuildOpenDisplay(reloaded_compression, controller.base_items(), changed);
    const int quick_row = RowIndex(quick_again, quick.text.c_str());
    Check(quick_row >= 0 && quick_again[quick_row].command == 99002,
          "fold: next file opens with its own live compression token pinned on the first level");
    controller.CloseMenu();
    controller.OpenMenu({base_rows.front()});
    const auto unsupported = controller.BuildOpenDisplay(reloaded_compression, controller.base_items(), changed);
    Check(RowIndex(unsupported, quick.text.c_str()) < 0,
          "fold: unsupported selection does not acquire a stale compression command");
    controller.CloseMenu();
    app::ContextMenuPrefs legacy_compression;
    legacy_compression.persist = false;
    legacy_compression.SetRowPlacement(L"x:quick compress to zip", app::MenuPlacement::Top);
    controller.OpenMenu({base_rows.front(), quick});
    const auto migration = controller.BuildOpenDisplay(legacy_compression, controller.base_items(), changed);
    const int inherited = RowIndex(migration, quick.text.c_str());
    Check(inherited >= 0 && legacy_compression.RowPlacement(quick.placement_key) == app::MenuPlacement::Top &&
          legacy_compression.RowPlacement(L"x:quick compress to zip") == app::MenuPlacement::Default,
          "fold: matching older pin is migrated without requiring another click");
    Check(inherited >= 0 && controller.TogglePin(legacy_compression, migration[inherited].context_command, text, top) &&
          !top && legacy_compression.RowPlacement(quick.placement_key) == app::MenuPlacement::More &&
          legacy_compression.RowPlacement(L"x:quick compress to zip") == app::MenuPlacement::Default,
          "fold: a matching old title is preserved until explicitly unpinned");
    controller.CloseMenu();
    // Updating a placeholder must retain the row slot and update the action.
    auto fresh_quick = quick;
    fresh_quick.text = L"Compress this file";
    fresh_quick.command = 99120;
    const auto live_quick = app::ReconcileCtxDisplay({quick}, {fresh_quick}, nullptr);
    Check(live_quick.size() == 1 && live_quick[0].command == 99120 && live_quick[0].enabled,
          "fold: title changes in a live menu never retain the stale command token");

    // 常用: a row used three times or more in 「更多」 shows a lit tinted pin,
    // and the latest used rows lead 「更多」 under 「最近用过」.
    auto& usage = app::MenuUsage::Instance();
    usage.Clear();
    const int64_t today = app::MenuUsage::Today();
    for (uint64_t stamp = 1; stamp <= 4; ++stamp) usage.Record(L"p:gamma", today, stamp);
    usage.Record(L"p:beta", today, 5);
    app::ContextMenuPrefs used_prefs;  // Gamma was hidden above
    used_prefs.persist = false;
    used_prefs.menu_layout = app::MenuLayout::Compact;
    used_prefs.SetRowPlacement(L"p:alpha", app::MenuPlacement::Top);
    controller.OpenMenu(base_rows);
    const auto used = controller.BuildOpenDisplay(used_prefs, controller.base_items(), changed);
    const auto* used_more = FoldMoreRow(used);
    const auto* gamma = FoldChild(used_more, L"Gamma");
    const auto* beta_used = FoldChild(used_more, L"Beta");
    Check(gamma && gamma->trailing_glyph == L"\xE840" && gamma->trailing_lit && gamma->trailing_glyph_always,
          "fold: a row used 4 times shows the lit 常用 pin");
    Check(beta_used && beta_used->trailing_glyph == L"\xE718" && !beta_used->trailing_lit,
          "fold: a row used once keeps the plain pin");
    Check(used_more && used_more->children.size() > 2 && used_more->children[0].heading &&
          used_more->children[1].text == L"Beta" && used_more->children[2].text == L"Gamma",
          "fold: 「最近用过」 leads 「更多」, latest first");
    controller.CloseMenu();
    usage.Clear();
    return failures;
}
