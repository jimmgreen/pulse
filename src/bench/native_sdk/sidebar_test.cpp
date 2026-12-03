#include "../../app/extensions/icon_registry.h"
#include "../../app/extensions/native/diagnostics_adapter.h"
#include "../../app/extensions/native/dock_container.h"
#include "../../app/extensions/native/sidebar_adapter.h"
#include "../../app/extensions/sidebar_registry.h"
#include "../../ui/extension_dock_types.h"
#include "../../../sdk/native/include/pulse/ui_mount.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace pulse::extensions;
using namespace pulse::extensions::native;
using namespace pulse::ui;

static_assert(sizeof(PulseSidebarSectionDesc) == 80);
static_assert(sizeof(PulseSidebarItemDesc) == 160);
static_assert(sizeof(PulseSidebarV1) == 56);

namespace {

int g_failures = 0;

void Check(bool pass, const char* label) {
    std::printf("[%s] %s\n", pass ? "PASS" : "FAIL", label);
    if (!pass) ++g_failures;
}

PulseStringView S(std::string_view sv) noexcept {
    return {sv.empty() ? nullptr : sv.data(), static_cast<uint32_t>(sv.size())};
}

PulseSidebarSectionDesc MakeSectionDesc(std::string_view id, std::string_view title,
                                        std::string_view rail_title = {},
                                        std::string_view icon = {},
                                        uint32_t tone = PULSE_SIDEBAR_TONE_DEFAULT,
                                        uint32_t flags = 0) {
    PulseSidebarSectionDesc d{};
    d.size = sizeof(d);
    d.flags = flags;
    d.id = S(id);
    d.title = S(title);
    d.rail_title = S(rail_title);
    d.icon = S(icon);
    d.icon_tone = tone;
    return d;
}

PulseSidebarItemDesc MakeItemDesc(std::string_view id, std::string_view label,
                                  std::string_view parent_id = {},
                                  uint32_t action_kind = PULSE_SIDEBAR_ACTION_NONE,
                                  std::string_view target_path = {},
                                  PulseSidebarActivateFn on_activate = nullptr,
                                  PulseSidebarToggleExpandFn on_toggle = nullptr,
                                  void* user = nullptr,
                                  uint32_t flags = 0) {
    PulseSidebarItemDesc d{};
    d.size = sizeof(d);
    d.flags = flags;
    d.id = S(id);
    d.parent_id = S(parent_id);
    d.label = S(label);
    d.action_kind = action_kind;
    d.target_path = S(target_path);
    d.on_activate = on_activate;
    d.on_toggle_expand = on_toggle;
    d.user = user;
    return d;
}

void TestSidebarAbiAndValidation() {
    sidebar::Registry reg;
    auto diag = std::make_shared<DiagnosticsSink>();
    bool live = true;
    SidebarAdapter adapter("pkg.alpha", [&] { return live; }, diag, nullptr, &reg, 0x1001);

    PulseSidebarV1 tbl{};
    Check(adapter.Query(0, &tbl, sizeof(tbl)) == PULSE_ERROR_ABI &&
          adapter.Query(2, &tbl, sizeof(tbl)) == PULSE_ERROR_ABI &&
          adapter.Query(PULSE_SIDEBAR_VERSION_1, nullptr, sizeof(tbl)) == PULSE_ERROR_ARGUMENT &&
          adapter.Query(PULSE_SIDEBAR_VERSION_1, &tbl, sizeof(tbl) - 1) == PULSE_ERROR_ARGUMENT &&
          adapter.Query(PULSE_SIDEBAR_VERSION_1, &tbl, sizeof(tbl)) == PULSE_OK &&
          tbl.size == sizeof(PulseSidebarV1) && tbl.version == PULSE_SIDEBAR_VERSION_1,
          "sidebar Query validates ABI version, table size, and non-null pointer");

    // Register a custom package icon to verify icon resolution.
    PulseIconLayer layer{};
    layer.size = sizeof(layer);
    layer.draw_flags = PULSE_ICON_DRAW_STROKE;
    layer.color_role = PULSE_ICON_COLOR_INHERIT;
    layer.path_data = S("M2 2 L14 14");
    PulseIconDescriptor icon_desc{};
    icon_desc.size = sizeof(icon_desc);
    icon_desc.name = S("branch");
    icon_desc.layers = &layer;
    icon_desc.layer_count = 1;
    PulseIconId custom_icon = 0;
    Check(icons::GlobalRegistry().RegisterDynamic("pkg.alpha", &icon_desc, &custom_icon) == PULSE_OK &&
          custom_icon >= PULSE_ICON_CUSTOM_MIN,
          "register custom icon for sidebar icon resolution");

    PulseSidebarSectionHandle bad_h = 99;
    auto bad_sec = MakeSectionDesc("s1", "Good");
    bad_sec.size = sizeof(bad_sec) - 4;
    Check(tbl.register_section(tbl.context, &bad_sec, &bad_h) == PULSE_ERROR_ABI && bad_h == 0,
          "register_section rejects undersized struct");

    bad_sec = MakeSectionDesc("../bad", "Title");
    Check(tbl.register_section(tbl.context, &bad_sec, &bad_h) == PULSE_ERROR_ARGUMENT &&
          diag->Read().field == "id",
          "register_section rejects invalid ASCII id and records diagnostics");

    bad_sec = MakeSectionDesc("s1", "Line\nBreak");
    Check(tbl.register_section(tbl.context, &bad_sec, &bad_h) == PULSE_ERROR_ARGUMENT &&
          diag->Read().field == "title",
          "register_section rejects control characters in title");

    bad_sec = MakeSectionDesc("s1", "Good", "Rail", "nonexistent_icon");
    Check(tbl.register_section(tbl.context, &bad_sec, &bad_h) == PULSE_ERROR_ARGUMENT &&
          diag->Read().field == "icon",
          "register_section rejects unknown icon name");

    bad_sec = MakeSectionDesc("s1", "Good", "Rail", "icon:branch", PULSE_SIDEBAR_TONE_DANGER + 1);
    Check(tbl.register_section(tbl.context, &bad_sec, &bad_h) == PULSE_ERROR_ARGUMENT,
          "register_section rejects out-of-range icon_tone");

    bad_sec = MakeSectionDesc("s1", "Good", "Rail", "icon:branch", PULSE_SIDEBAR_TONE_ACCENT, 0x80u);
    Check(tbl.register_section(tbl.context, &bad_sec, &bad_h) == PULSE_ERROR_ARGUMENT,
          "register_section rejects undocumented flags");

    auto good_sec = MakeSectionDesc("git", "Git Repos", "Git", "icon:branch", PULSE_SIDEBAR_TONE_ACCENT);
    PulseSidebarSectionHandle sec_h = 0;
    Check(tbl.register_section(tbl.context, &good_sec, &sec_h) == PULSE_OK && sec_h != 0,
          "register_section succeeds with package custom icon and accent tone");

    const auto sections = reg.BuildSections(0x1001);
    Check(sections.size() == 1 && sections[0].section_id == sidebar::kExtensionSidebarSectionIdBase &&
          sidebar::IsExtensionSidebarSectionId(sections[0].section_id) &&
          sections[0].stable_key == "pkg.alpha/git" && sections[0].icon_id == custom_icon &&
          sections[0].icon_tone == PULSE_SIDEBAR_TONE_ACCENT && sections[0].rail_title == L"Git",
          "BuildSections produces section_id=100, stable_key, resolved custom icon, and rail title");

    // Non-UI thread calls to UI-only methods must fail with PULSE_ERROR_STATE.
    PulseStatus wt_query = PULSE_OK, wt_reg = PULSE_OK, wt_upsert = PULSE_OK, wt_rem = PULSE_OK, wt_unreg = PULSE_OK;
    std::thread worker([&] {
        PulseSidebarV1 dummy{};
        wt_query = adapter.Query(PULSE_SIDEBAR_VERSION_1, &dummy, sizeof(dummy));
        PulseSidebarSectionHandle h = 0;
        auto s2 = MakeSectionDesc("s2", "S2");
        wt_reg = tbl.register_section(tbl.context, &s2, &h);
        auto item = MakeItemDesc("n1", "Node");
        wt_upsert = tbl.upsert_item(tbl.context, sec_h, &item);
        wt_rem = tbl.remove_item(tbl.context, sec_h, S("n1"));
        wt_unreg = tbl.unregister_section(tbl.context, sec_h);
    });
    worker.join();
    Check(wt_query == PULSE_ERROR_STATE && wt_reg == PULSE_ERROR_STATE &&
          wt_upsert == PULSE_ERROR_STATE && wt_rem == PULSE_ERROR_STATE &&
          wt_unreg == PULSE_ERROR_STATE,
          "UI-only pulse.sidebar methods reject non-owner thread with PULSE_ERROR_STATE");

    icons::GlobalRegistry().UnregisterDynamic("pkg.alpha", custom_icon);
}

void TestSidebarQuotasAndWindowIsolation() {
    sidebar::Registry reg;
    constexpr uintptr_t kWinA = 0x2001;
    constexpr uintptr_t kWinB = 0x2002;

    std::vector<std::unique_ptr<SidebarAdapter>> adapters;
    std::vector<PulseSidebarV1> tables;
    for (int i = 0; i < 5; ++i) {
        adapters.push_back(std::make_unique<SidebarAdapter>(
            "pkg." + std::to_string(i), [] { return true; }, nullptr, nullptr, &reg, kWinA));
        PulseSidebarV1 t{};
        (void)adapters.back()->Query(PULSE_SIDEBAR_VERSION_1, &t, sizeof(t));
        tables.push_back(t);
    }

    // Per-package limit = 2 sections; duplicate id rejected; global limit = 8 sections.
    PulseSidebarSectionHandle pkg0_s1 = 0, pkg0_s2 = 0, pkg0_dup = 0, pkg0_s3 = 0;
    auto d1 = MakeSectionDesc("sec1", "Sec 1");
    auto d2 = MakeSectionDesc("sec2", "Sec 2");
    auto d3 = MakeSectionDesc("sec3", "Sec 3");
    Check(tables[0].register_section(tables[0].context, &d1, &pkg0_s1) == PULSE_OK &&
          tables[0].register_section(tables[0].context, &d1, &pkg0_dup) == PULSE_ERROR_STATE &&
          tables[0].register_section(tables[0].context, &d2, &pkg0_s2) == PULSE_OK &&
          tables[0].register_section(tables[0].context, &d3, &pkg0_s3) == PULSE_ERROR_STATE,
          "sidebar enforces 2 sections/package limit and rejects duplicate section ids");

    // Fill packages 1..3 (6 more sections => total 8 in WinA).
    for (size_t p = 1; p <= 3; ++p) {
        PulseSidebarSectionHandle ha = 0, hb = 0;
        auto a = MakeSectionDesc("a", "A");
        auto b = MakeSectionDesc("b", "B");
        Check(tables[p].register_section(tables[p].context, &a, &ha) == PULSE_OK &&
              tables[p].register_section(tables[p].context, &b, &hb) == PULSE_OK,
              "register pair of sections toward 8-section global cap");
    }
    const auto win_a_sections = reg.BuildSections(kWinA);
    bool ids_sequential = (win_a_sections.size() == 8);
    for (size_t i = 0; i < win_a_sections.size(); ++i) {
        if (win_a_sections[i].section_id != static_cast<int>(100 + i)) ids_sequential = false;
    }
    PulseSidebarSectionHandle overflow = 0;
    auto ov_desc = MakeSectionDesc("overflow", "Overflow");
    Check(ids_sequential &&
          tables[4].register_section(tables[4].context, &ov_desc, &overflow) == PULSE_ERROR_STATE,
          "global 8-section cap rejects 9th section and assigns section_id 100..107");

    // Independent window WinB has its own 8-section budget.
    SidebarAdapter win_b_adapter("pkg.winb", [] { return true; }, nullptr, nullptr, &reg, kWinB);
    PulseSidebarV1 tbl_b{};
    (void)win_b_adapter.Query(PULSE_SIDEBAR_VERSION_1, &tbl_b, sizeof(tbl_b));
    PulseSidebarSectionHandle b_sec = 0;
    auto b_desc = MakeSectionDesc("bsec", "WinB Sec", "", "", PULSE_SIDEBAR_TONE_DEFAULT,
                                  PULSE_SIDEBAR_SECTION_COLLAPSED);
    Check(tbl_b.register_section(tbl_b.context, &b_desc, &b_sec) == PULSE_OK &&
          reg.BuildSections(kWinB).size() == 1 && reg.BuildSections(kWinB)[0].collapsed,
          "independent window keeps separate section quota and honors initial collapsed flag");

    // Toggle collapse by section_id = 100.
    Check(reg.ToggleSectionCollapsedBySectionId(kWinB, 100) &&
          !reg.BuildSections(kWinB)[0].collapsed &&
          !reg.ToggleSectionCollapsedBySectionId(kWinB, 5),
          "ToggleSectionCollapsedBySectionId toggles plugin section and ignores built-in section ids");

    // Unregistering frees a slot in WinA.
    Check(tables[0].unregister_section(tables[0].context, pkg0_s2) == PULSE_OK &&
          tables[4].register_section(tables[4].context, &ov_desc, &overflow) == PULSE_OK,
          "unregister_section frees global slot for another package");

    // 32 items/section quota + in-place update allowed at full capacity.
    bool filled_32 = true;
    for (int i = 0; i < 32; ++i) {
        const std::string id_str = "item_" + std::to_string(i);
        const std::string label_str = "Item " + std::to_string(i);
        auto item = MakeItemDesc(id_str, label_str);
        if (tables[0].upsert_item(tables[0].context, pkg0_s1, &item) != PULSE_OK) filled_32 = false;
    }
    auto item_33 = MakeItemDesc("item_32", "Overflow");
    auto item_update = MakeItemDesc("item_0", "Updated Item 0");
    Check(filled_32 &&
          tables[0].upsert_item(tables[0].context, pkg0_s1, &item_33) == PULSE_ERROR_STATE &&
          tables[0].upsert_item(tables[0].context, pkg0_s1, &item_update) == PULSE_OK &&
          reg.ItemCount(pkg0_s1) == 32 &&
          reg.BuildSections(kWinA)[0].items[0].label == L"Updated Item 0",
          "section enforces 32-item limit while allowing in-place upsert of existing items");
}

void TestTwoLevelTreeAndCallbacks() {
    sidebar::Registry reg;
    SidebarAdapter adapter("pkg.tree", [] { return true; }, nullptr, nullptr, &reg, 0x3001);
    PulseSidebarV1 tbl{};
    Check(adapter.Query(PULSE_SIDEBAR_VERSION_1, &tbl, sizeof(tbl)) == PULSE_OK, "query tree adapter");

    PulseSidebarSectionHandle sec = 0;
    auto sec_desc = MakeSectionDesc("projects", "Projects");
    Check(tbl.register_section(tbl.context, &sec_desc, &sec) == PULSE_OK, "register tree section");

    struct CallbackState {
        PulseSidebarV1* tbl = nullptr;
        SidebarAdapter* adapter = nullptr;
        int activate_calls = 0;
        int toggle_calls = 0;
        bool last_expanded = false;
        bool callback_active_inside = false;
        std::string last_item_id;
        bool lazy_insert_on_expand = false;
        bool self_remove_on_activate = false;
    } cb_state{&tbl, &adapter};

    const auto on_activate = [](void* user, PulseSidebarSectionHandle section, PulseStringView id) {
        auto& st = *static_cast<CallbackState*>(user);
        ++st.activate_calls;
        st.callback_active_inside = st.adapter->CallbackActive();
        st.last_item_id.assign(id.data ? id.data : "", id.length);
        if (st.self_remove_on_activate) {
            (void)st.tbl->remove_item(st.tbl->context, section, id);
        }
    };
    const auto on_toggle = [](void* user, PulseSidebarSectionHandle section, PulseStringView id, uint32_t expanded) {
        auto& st = *static_cast<CallbackState*>(user);
        ++st.toggle_calls;
        st.last_expanded = expanded != 0;
        st.callback_active_inside = st.adapter->CallbackActive();
        st.last_item_id.assign(id.data ? id.data : "", id.length);
        if (st.lazy_insert_on_expand && expanded) {
            auto lazy_child = MakeItemDesc("lazy_c", "Lazy Child", "root_a",
                                           PULSE_SIDEBAR_ACTION_NAVIGATE, "pulse:this-pc");
            (void)st.tbl->upsert_item(st.tbl->context, section, &lazy_child);
        }
    };

    // Root collapsed initially, expandable with toggle callback.
    auto root_a = MakeItemDesc("root_a", "Workspace A", "", PULSE_SIDEBAR_ACTION_COMMAND, "",
                               on_activate, on_toggle, &cb_state, PULSE_SIDEBAR_ITEM_EXPANDABLE);
    auto child_1 = MakeItemDesc("child_1", "Sub 1", "root_a", PULSE_SIDEBAR_ACTION_NAVIGATE, "C:\\Projects\\A");
    auto bad_grandchild = MakeItemDesc("grand_1", "Depth 3", "child_1");
    auto bad_child_expand = MakeItemDesc("child_exp", "Bad Expand", "root_a",
                                         PULSE_SIDEBAR_ACTION_NONE, "", nullptr, nullptr, nullptr,
                                         PULSE_SIDEBAR_ITEM_EXPANDABLE);
    auto bad_missing_parent = MakeItemDesc("orphan", "Orphan", "no_such_root");
    auto bad_self_parent = MakeItemDesc("self_loop", "Loop", "self_loop");

    Check(tbl.upsert_item(tbl.context, sec, &root_a) == PULSE_OK &&
          tbl.upsert_item(tbl.context, sec, &child_1) == PULSE_OK &&
          tbl.upsert_item(tbl.context, sec, &bad_grandchild) == PULSE_ERROR_ARGUMENT &&
          tbl.upsert_item(tbl.context, sec, &bad_child_expand) == PULSE_ERROR_ARGUMENT &&
          tbl.upsert_item(tbl.context, sec, &bad_missing_parent) == PULSE_ERROR_ARGUMENT &&
          tbl.upsert_item(tbl.context, sec, &bad_self_parent) == PULSE_ERROR_ARGUMENT,
          "2-level tree allows indent 0/1 and rejects depth 3, expandable children, orphans, and self-parent");

    // Reparenting a root that has children under another root must fail.
    auto root_b = MakeItemDesc("root_b", "Workspace B");
    auto reparent_root_a = MakeItemDesc("root_a", "Workspace A", "root_b");
    Check(tbl.upsert_item(tbl.context, sec, &root_b) == PULSE_OK &&
          tbl.upsert_item(tbl.context, sec, &reparent_root_a) == PULSE_ERROR_STATE,
          "reparenting a root item with existing children is rejected");

    // Collapsed root hides child_1; expanding reveals child_1 and runs reentrant lazy-insert cleanly.
    auto built = reg.BuildSections(0x3001);
    Check(built.size() == 1 && built[0].items.size() == 2 &&
          built[0].items[0].id == "root_a" && built[0].items[0].indent == 0 &&
          built[0].items[0].expandable && !built[0].items[0].expanded &&
          built[0].items[1].id == "root_b",
          "collapsed root hides its children while showing expandable chevron");

    const uint64_t root_handle = built[0].items[0].handle;
    const uint64_t rev_before = reg.Revision();
    cb_state.lazy_insert_on_expand = true;
    Check(reg.ToggleExpand(root_handle) && reg.Revision() > rev_before &&
          cb_state.toggle_calls == 1 && cb_state.last_expanded &&
          cb_state.callback_active_inside && !adapter.CallbackActive(),
          "ToggleExpand expands root, bumps Revision, fires on_toggle_expand, and allows reentrant upsert");

    built = reg.BuildSections(0x3001);
    Check(built[0].items.size() == 4 &&
          built[0].items[0].id == "root_a" && built[0].items[0].indent == 0 &&
          built[0].items[1].id == "child_1" && built[0].items[1].indent == 1 &&
          built[0].items[2].id == "lazy_c" && built[0].items[2].indent == 1 &&
          built[0].items[3].id == "root_b" && built[0].items[3].indent == 0,
          "expanded root emits children (indent=1) in insertion order immediately below parent");

    // Click dispatch: NAVIGATE vs COMMAND (with reentrant self-remove).
    const auto nav_res = reg.ActivateItem(built[0].items[1].handle);
    const auto vfs_or_pc = reg.ActivateItem(built[0].items[2].handle);
    Check(nav_res.kind == sidebar::ActivationKind::Navigate && nav_res.target_path == L"C:\\Projects\\A" &&
          vfs_or_pc.kind == sidebar::ActivationKind::Navigate && vfs_or_pc.target_path == L"pulse:this-pc",
          "ActivateItem returns Navigate with validated target_path");

    cb_state.self_remove_on_activate = true;
    const auto cmd_res = reg.ActivateItem(root_handle);
    Check(cmd_res.kind == sidebar::ActivationKind::Command &&
          cb_state.activate_calls == 1 && cb_state.last_item_id == "root_a" &&
          cb_state.callback_active_inside && !adapter.CallbackActive() &&
          reg.ItemCount(sec) == 1 && reg.BuildSections(0x3001)[0].items[0].id == "root_b",
          "COMMAND callback runs safely, allows reentrant remove_item, and cascade-deletes children");

    // Calling ActivateItem on deleted handle is a safe no-op.
    const auto stale_res = reg.ActivateItem(root_handle);
    Check(stale_res.kind == sidebar::ActivationKind::None && cb_state.activate_calls == 1,
          "ActivateItem on removed item handle does not invoke stale callback");
}

void TestPathAllowlist() {
    sidebar::Registry reg;
    SidebarAdapter adapter("pkg.paths", [] { return true; }, nullptr, nullptr, &reg, 0x4001);
    PulseSidebarV1 tbl{};
    (void)adapter.Query(PULSE_SIDEBAR_VERSION_1, &tbl, sizeof(tbl));
    PulseSidebarSectionHandle sec = 0;
    auto sec_desc = MakeSectionDesc("paths", "Paths");
    (void)tbl.register_section(tbl.context, &sec_desc, &sec);

    const char* allowed[] = {
        "C:\\",
        "C:\\Users\\Alice\\Documents",
        "d:/work/pulse/src",
        "pulse:vfs:pulse.7zip/archive-1",
        "pulse:vfs:pulse.7zip/archive-1/nested/dir",
        "pulse:this-pc",
    };
    bool all_allowed_ok = true;
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) {
        const std::string id_str = "ok_" + std::to_string(i);
        auto item = MakeItemDesc(id_str, "OK", "",
                                 PULSE_SIDEBAR_ACTION_NAVIGATE, allowed[i]);
        if (tbl.upsert_item(tbl.context, sec, &item) != PULSE_OK) {
            std::printf("[INFO] unexpectedly rejected allowed path: %s\n", allowed[i]);
            all_allowed_ok = false;
        }
    }
    Check(all_allowed_ok, "path allowlist accepts local drive paths, valid pulse:vfs: URIs, and pulse:this-pc");

    const char* rejected[] = {
        "",
        "relative\\folder",
        "C:relative",
        "C:\\Users\\..\\Windows",
        "C:\\dir\\file:ads",
        "C:\\dir\\bad*name",
        "\\\\server\\share\\folder",
        "\\\\?\\C:\\Windows",
        "\\\\.\\pipe\\test",
        "pulse:THIS-PC",
        "pulse:settings:ai",
        "pulse:settings:general",
        "pulse:recycle",
        "pulse:new-window",
        "pulse:vfs:",
        "pulse:vfs:pkg/mount/../escape",
        "https://example.com",
        "file:///C:/Windows",
        "::{20D04FE0-3AEA-1069-A2D8-08002B30309D}",
    };
    bool all_rejected_ok = true;
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); ++i) {
        const std::string id_str = "bad_" + std::to_string(i);
        auto item = MakeItemDesc(id_str, "Bad", "",
                                 PULSE_SIDEBAR_ACTION_NAVIGATE, rejected[i]);
        if (tbl.upsert_item(tbl.context, sec, &item) != PULSE_ERROR_ARGUMENT) {
            std::printf("[INFO] unexpectedly accepted rejected path: %s\n", rejected[i]);
            all_rejected_ok = false;
        }
    }
    Check(all_rejected_ok, "path allowlist rejects UNC, device, relative, traversal, ADS, URLs, and non-whitelisted pulse: URIs");
}

void TestCrossThreadBadgesAndCleanup() {
    sidebar::Registry reg;
    std::atomic<int> wakes{0};
    std::atomic<int> changes{0};
    reg.SetChangedCallback([&] { changes.fetch_add(1, std::memory_order_relaxed); });

    SidebarAdapter adapter("pkg.sync", [] { return true; }, nullptr,
                           [&] { wakes.fetch_add(1, std::memory_order_relaxed); },
                           &reg, 0x5001);
    PulseSidebarV1 tbl{};
    (void)adapter.Query(PULSE_SIDEBAR_VERSION_1, &tbl, sizeof(tbl));

    PulseSidebarSectionHandle sec = 0;
    auto sec_desc = MakeSectionDesc("sync", "Sync Status");
    (void)tbl.register_section(tbl.context, &sec_desc, &sec);
    for (int i = 0; i < 4; ++i) {
        const std::string id_str = "w" + std::to_string(i);
        const std::string label_str = "Worker " + std::to_string(i);
        auto item = MakeItemDesc(id_str, label_str);
        (void)tbl.upsert_item(tbl.context, sec, &item);
    }

    const uint64_t rev_start = reg.Revision();
    std::atomic<int> ok_updates{0};
    std::atomic<int> bad_rejected{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t] {
            const std::string item_id = "w" + std::to_string(t);
            // Invalid badge calls from background thread must be rejected safely.
            if (tbl.set_item_badge(tbl.context, sec, S(item_id), S("bad\nctrl"), PULSE_SIDEBAR_TONE_ACCENT) == PULSE_ERROR_ARGUMENT)
                bad_rejected.fetch_add(1, std::memory_order_relaxed);
            if (tbl.set_item_badge(tbl.context, sec, S(item_id), S("ok"), PULSE_SIDEBAR_TONE_DANGER + 1) == PULSE_ERROR_ARGUMENT)
                bad_rejected.fetch_add(1, std::memory_order_relaxed);
            if (tbl.set_item_badge(tbl.context, sec, S("missing"), S("1"), PULSE_SIDEBAR_TONE_DEFAULT) == PULSE_ERROR_ARGUMENT)
                bad_rejected.fetch_add(1, std::memory_order_relaxed);

            for (int k = 1; k <= 100; ++k) {
                const std::string badge = std::to_string(k);
                const uint32_t tone = static_cast<uint32_t>(k % (PULSE_SIDEBAR_TONE_DANGER + 1));
                if (tbl.set_item_badge(tbl.context, sec, S(item_id), S(badge), tone) == PULSE_OK) {
                    ok_updates.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    // Concurrently read snapshots on UI thread while background workers write badges.
    for (int r = 0; r < 50; ++r) {
        const auto snap = reg.BuildSections(0x5001);
        if (snap.size() != 1 || snap[0].items.size() != 4) {
            Check(false, "concurrent BuildSections returned consistent snapshot");
            break;
        }
    }
    for (auto& th : workers) th.join();

    const auto final_snap = reg.BuildSections(0x5001);
    bool all_100 = final_snap.size() == 1 && final_snap[0].items.size() == 4;
    for (int i = 0; i < 4 && all_100; ++i) {
        if (final_snap[0].items[static_cast<size_t>(i)].badge != L"100") all_100 = false;
    }
    Check(ok_updates.load() == 400 && bad_rejected.load() == 12 && all_100 &&
          reg.Revision() >= rev_start + 400 && wakes.load() == 400 && changes.load() >= 400,
          "any-thread set_item_badge updates 400x across 4 threads, bumps Revision, wakes UI, and validates errors");

    // Empty badge clears text.
    Check(tbl.set_item_badge(tbl.context, sec, S("w0"), S(""), PULSE_SIDEBAR_TONE_DEFAULT) == PULSE_OK &&
          reg.BuildSections(0x5001)[0].items[0].badge.empty(),
          "set_item_badge with empty string clears badge");

    // Close cleanup: removes all sections, and background/UI set_item_badge immediately returns STATE.
    adapter.Close();
    PulseStatus after_close_bg = PULSE_OK;
    std::thread late([&] {
        after_close_bg = tbl.set_item_badge(tbl.context, sec, S("w0"), S("late"), PULSE_SIDEBAR_TONE_WARNING);
    });
    late.join();
    Check(reg.SectionCount(0x5001) == 0 && reg.BuildSections(0x5001).empty() &&
          after_close_bg == PULSE_ERROR_STATE &&
          tbl.set_item_badge(tbl.context, sec, S("w0"), S("late"), PULSE_SIDEBAR_TONE_WARNING) == PULSE_ERROR_STATE,
          "Close removes owned sections and rejects subsequent UI and background set_item_badge calls");
}

void TestDockContainerCoexistenceAndTabStrip() {
    DockContainer dock;
    constexpr uintptr_t kOwnerA = 0x9001;
    constexpr uintptr_t kOwnerB = 0x9002;

    struct FakePanel {
        uint64_t id = 0;
        bool visible = false;
        bool tab_strip_hosted = false;
        int activate_count = 0;
        int deactivate_count = 0;
        int dispatch_mount_count = 0;
        int layout_changed_count = 0;
        int close_request_count = 0;
        std::string preserved_state;
    };

    bool host_visible = false;
    int host_override = -1;
    int host_vis_calls = 0;

    std::vector<std::unique_ptr<FakePanel>> panels;
    auto make_entry = [&](uint64_t id, std::wstring title, uint32_t placement, int ov, bool self_remove_on_close = true) {
        auto p = std::make_unique<FakePanel>();
        p->id = id;
        p->preserved_state = "state-" + std::to_string(id);
        FakePanel* raw = p.get();
        panels.push_back(std::move(p));

        DockPanelEntry entry;
        entry.panel_id = id;
        entry.package_id = "pkg." + std::to_string(id);
        entry.title = std::move(title);
        entry.icon_id = static_cast<uint32_t>(id);
        entry.placement = placement;
        entry.dock_override = ov;
        entry.callbacks.on_activate = [raw](bool hosted, bool dispatch_mount) {
            raw->visible = true;
            raw->tab_strip_hosted = hosted;
            ++raw->activate_count;
            if (dispatch_mount) ++raw->dispatch_mount_count;
        };
        entry.callbacks.on_deactivate = [raw]() {
            raw->visible = false;
            ++raw->deactivate_count;
        };
        entry.callbacks.on_layout_changed = [raw](bool hosted) {
            raw->tab_strip_hosted = hosted;
            ++raw->layout_changed_count;
        };
        entry.callbacks.on_request_close = [&dock, raw, self_remove_on_close, kOwnerA]() {
            ++raw->close_request_count;
            if (self_remove_on_close) dock.Remove(kOwnerA, raw->id);
        };
        entry.callbacks.on_host_visibility = [&](bool vis, int override_val) {
            host_visible = vis;
            host_override = override_val;
            ++host_vis_calls;
        };
        return entry;
    };

    // Legacy sidebar blocks docking until released.
    dock.SetLegacySidebar(kOwnerA, true);
    Check(!dock.CanDock(kOwnerA, 1) && !dock.DockOrActivate(kOwnerA, make_entry(1, L"Blocked", PULSE_UI_MOUNT_SIDEBAR, -1)),
          "legacy sidebar blocks native dock acquisition");
    dock.SetLegacySidebar(kOwnerA, false);
    panels.clear();

    // Panel 1: single panel => Tab Strip height = 0 (100% identical to legacy).
    Check(dock.DockOrActivate(kOwnerA, make_entry(1, L"Panel 1", PULSE_UI_MOUNT_SIDEBAR, -1), false) &&
          dock.Occupied(kOwnerA) && dock.PanelCount(kOwnerA) == 1 && dock.ActivePanelId(kOwnerA) == 1 &&
          host_visible && host_override == -1 && panels[0]->visible && !panels[0]->tab_strip_hosted &&
          panels[0]->dispatch_mount_count == 0,
          "first docked panel activates without tab strip and coalesces mount event");

    const auto single_view = dock.View(kOwnerA);
    const ExtensionDockRectF dock_box{900.0f, 60.0f, 1200.0f, 780.0f};
    const auto single_geom = ComputeExtensionDockGeometry(dock_box, single_view.tabs.size(), 1.5f);
    Check(single_view.Visible() && !single_view.ShowTabStrip() && single_view.TabStripHeightDip() == 0.0f &&
          single_geom.strip.Empty() && single_geom.content.top == dock_box.top &&
          single_geom.content.bottom == dock_box.bottom && single_geom.tabs.empty(),
          "single panel produces Tab Strip height == 0 and full content rect");

    // Dock panels 2..8 (mixing SIDEBAR, SIDEBAR_RIGHT, BOTTOM) => all 8 coexist, 9th rejected.
    bool docked_all_8 = true;
    for (uint64_t id = 2; id <= 8; ++id) {
        const uint32_t pl = (id % 3 == 0) ? PULSE_UI_MOUNT_BOTTOM
                          : (id % 2 == 0) ? PULSE_UI_MOUNT_SIDEBAR_RIGHT
                                          : PULSE_UI_MOUNT_SIDEBAR;
        const int ov = (pl == PULSE_UI_MOUNT_BOTTOM) ? 1 : (pl == PULSE_UI_MOUNT_SIDEBAR_RIGHT ? 0 : -1);
        if (!dock.DockOrActivate(kOwnerA, make_entry(id, L"Panel " + std::to_wstring(id), pl, ov), false)) {
            docked_all_8 = false;
        }
    }
    Check(docked_all_8 && dock.PanelCount(kOwnerA) == 8 && dock.ActivePanelId(kOwnerA) == 8 &&
          !dock.CanDock(kOwnerA, 9) &&
          !dock.DockOrActivate(kOwnerA, make_entry(9, L"Overflow 9", PULSE_UI_MOUNT_SIDEBAR, -1), false),
          "dock supports up to 8 coexisting panels across SIDEBAR/SIDEBAR_RIGHT/BOTTOM and rejects 9th");
    panels.pop_back(); // Drop unused 9th fake panel.

    // Previous panels 1..7 were deactivated (hidden) while retaining state; only panel 8 is visible.
    bool only_8_visible = panels[7]->visible && panels[7]->tab_strip_hosted;
    for (size_t i = 0; i < 7; ++i) {
        if (panels[i]->visible || panels[i]->deactivate_count != 1 ||
            panels[i]->preserved_state != "state-" + std::to_string(i + 1)) {
            only_8_visible = false;
        }
    }
    Check(only_8_visible, "background panels hide cleanly via on_deactivate while preserving state");

    // Independent owner B has its own 8-panel capacity.
    DockPanelEntry b_entry;
    b_entry.panel_id = 101;
    b_entry.title = L"Owner B";
    Check(dock.CanDock(kOwnerB, 101) && dock.DockOrActivate(kOwnerB, std::move(b_entry), false) &&
          dock.PanelCount(kOwnerB) == 1 && dock.PanelCount(kOwnerA) == 8,
          "dock containers are isolated per owner handle");

    // Multi-panel Tab Strip geometry (32 DIP * scale) & hit testing.
    const auto multi_view = dock.View(kOwnerA);
    const auto multi_geom = ComputeExtensionDockGeometry(dock_box, multi_view.tabs.size(), 1.5f);
    Check(multi_view.ShowTabStrip() && multi_view.TabStripHeightDip() == 32.0f &&
          multi_view.active_index == 7 && multi_view.tabs.size() == 8 &&
          std::fabs(multi_geom.strip.Height() - 48.0f) < 0.01f &&
          std::fabs(multi_geom.content.top - (dock_box.top + 48.0f)) < 0.01f &&
          multi_geom.tabs.size() == 8,
          "multi-panel dock computes 32 DIP scaled Tab Strip and shifted content rect");

    // Hit test 3-tab geometry where close buttons fit cleanly.
    const auto geom3 = ComputeExtensionDockGeometry(dock_box, 3, 1.0f);
    bool is_close = false;
    const int hit_body = HitTestExtensionDockTabStrip(
        geom3, geom3.tabs[1].tab.left + 8.0f, 0.5f * (geom3.tabs[1].tab.top + geom3.tabs[1].tab.bottom), &is_close);
    bool is_close2 = false;
    const int hit_close = HitTestExtensionDockTabStrip(
        geom3, 0.5f * (geom3.tabs[2].close.left + geom3.tabs[2].close.right),
        0.5f * (geom3.tabs[2].close.top + geom3.tabs[2].close.bottom), &is_close2);
    const int hit_outside = HitTestExtensionDockTabStrip(geom3, dock_box.left + 10.0f, dock_box.top + 80.0f);
    Check(hit_body == 1 && !is_close && hit_close == 2 && is_close2 && hit_outside == -1,
          "HitTestExtensionDockTabStrip distinguishes tab body, close button, and content area");

    // Switching tabs: 8 (SIDEBAR_RIGHT) -> 3 (BOTTOM) -> 1 (SIDEBAR).
    Check(dock.ActivateTab(kOwnerA, 2) && dock.ActivePanelId(kOwnerA) == 3 &&
          !panels[7]->visible && panels[2]->visible && panels[2]->dispatch_mount_count == 1 &&
          host_override == 1,
          "ActivateTab hides previous panel, switches host dock_override, shows target, and dispatches mount");

    // Remove panels 4..8 (background panels), leaving [1, 2, 3] with 3 active (index 2).
    for (uint64_t id = 4; id <= 8; ++id) {
        Check(dock.Remove(kOwnerA, id), "remove background panel from dock");
    }
    Check(dock.PanelCount(kOwnerA) == 3 && dock.ActivePanelId(kOwnerA) == 3 && panels[2]->visible,
          "removing background panels preserves active panel");

    // Activate middle tab (id=2, index 1), then close it via CloseTab -> adjacent tab id=3 activates!
    Check(dock.ActivatePanel(kOwnerA, 2) && dock.ActivePanelId(kOwnerA) == 2 &&
          dock.CloseTab(kOwnerA, 1) && panels[1]->close_request_count == 1 &&
          dock.PanelCount(kOwnerA) == 2 && dock.ActivePanelId(kOwnerA) == 3 &&
          panels[2]->visible && panels[2]->tab_strip_hosted,
          "closing active middle tab activates next adjacent tab");

    // Now [1, 3] with 3 active. Remove background tab 1 -> drops 2 -> 1, Tab Strip disappears!
    const int layout_before = panels[2]->layout_changed_count;
    Check(dock.Remove(kOwnerA, 1) && dock.PanelCount(kOwnerA) == 1 &&
          dock.ActivePanelId(kOwnerA) == 3 && panels[2]->layout_changed_count == layout_before + 1 &&
          !panels[2]->tab_strip_hosted && !dock.View(kOwnerA).ShowTabStrip(),
          "removing background tab from 2->1 notifies active panel to drop tab strip and reclaim full rect");

    // Re-add panel 10 (now [3, 10] with 10 active at index 1), then close active last tab 10 -> falls back left to 3!
    Check(dock.DockOrActivate(kOwnerA, make_entry(10, L"Panel 10", PULSE_UI_MOUNT_SIDEBAR, -1, false), false) &&
          dock.CloseTab(kOwnerA, 1) && panels.back()->close_request_count == 1 &&
          dock.PanelCount(kOwnerA) == 1 && dock.ActivePanelId(kOwnerA) == 3 &&
          panels[2]->visible && !panels[2]->tab_strip_hosted,
          "closing active last tab falls back to left neighbor and hides tab strip at count==1");

    // Close final panel 3 -> count reaches 0, host dock hides!
    Check(dock.CloseTab(kOwnerA, 0) && !dock.Occupied(kOwnerA) && dock.PanelCount(kOwnerA) == 0 &&
          !dock.View(kOwnerA).Visible() && !host_visible && host_override == -1,
          "closing final docked panel hides host dock when count reaches zero");

    dock.ClearOwner(kOwnerB);
    Check(!dock.Occupied(kOwnerB), "ClearOwner removes all entries for owner teardown");
}

} // namespace

int main() {
    TestSidebarAbiAndValidation();
    TestSidebarQuotasAndWindowIsolation();
    TestTwoLevelTreeAndCallbacks();
    TestPathAllowlist();
    TestCrossThreadBadgesAndCleanup();
    TestDockContainerCoexistenceAndTabStrip();
    std::printf("sidebar_test: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
