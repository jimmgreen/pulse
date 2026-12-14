// session_window_test.cpp - Multi-window M0 baseline: the single-window session
// (window rect, maximized, layout tabs, tab groups, active tab) round-trips
// through SessionToJson / ParseSessionJson, and a frozen version-7 file keeps
// parsing to the same window. Session v8 (M4d, several windows) keeps these
// passing: old files migrate to windows[0], and the single-window fields that
// older versions read stay ahead of windows[] in the file.
#include "../app/session.h"
#include "../app/session_save.h"
#include "../app/app_model.h"
#include "../app/places.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace pulse::app;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

SessionSnapshot SampleSession() {
    SessionSnapshot s;
    s.window_rect = {120, 80, 1720, 1040};
    s.maximized = true;
    s.details_panel = true;
    s.details_panel_width = 360;

    LayoutTabSnapshot docs;
    docs.title = L"文档";
    docs.pinned = true;
    docs.group = 1;
    docs.layout = 0;
    PaneFolderSnapshot docs_pane;
    docs_pane.path = L"C:\\Users\\Example\\Documents";
    docs.panes.push_back(docs_pane);

    LayoutTabSnapshot work;
    work.title = L"";
    work.group = 1;
    work.layout = 1;
    work.focused = 1;
    work.split_ratios = {0.4f};
    PaneFolderSnapshot left, right;
    left.path = L"D:\\项目\\设计稿";
    left.view = pulse::ui::ViewMode::Details;
    right.path = L"\\\\nas\\share\\交付";
    work.panes = {left, right};

    s.layout_tabs = {docs, work};
    GroupSessionSnapshot group;
    group.id = 1;
    group.name = L"工作";
    group.color_rgb = 0x4CC2FF;
    s.tab_groups = {group};
    s.active_layout_tab = 1;
    return s;
}

void ExpectSampleWindow(const SessionSnapshot& got, const char* label) {
    std::string prefix = std::string(label) + ": ";
    auto check = [&](bool ok, const char* what) { Check(ok, (prefix + what).c_str()); };
    check(SameRect(got.window_rect, RECT{120, 80, 1720, 1040}), "window rect");
    check(got.maximized, "maximized");
    check(got.details_panel && got.details_panel_width == 360, "details panel state");
    check(got.layout_tabs.size() == 2, "two layout tabs");
    if (got.layout_tabs.size() != 2) return;
    const auto& docs = got.layout_tabs[0];
    const auto& work = got.layout_tabs[1];
    check(docs.title == L"文档" && docs.pinned && docs.group == 1, "first tab title, pin, group");
    check(docs.panes.size() == 1 && docs.panes[0].path == L"C:\\Users\\Example\\Documents",
          "first tab pane path");
    check(work.layout == 1 && work.focused == 1 && work.group == 1, "second tab layout, focus, group");
    check(work.panes.size() == 2 && work.panes[0].path == L"D:\\项目\\设计稿" &&
              work.panes[1].path == L"\\\\nas\\share\\交付",
          "second tab Unicode and UNC pane paths");
    check(work.split_ratios.size() == 1 && work.split_ratios[0] > 0.39f && work.split_ratios[0] < 0.41f,
          "split ratio");
    check(got.tab_groups.size() == 1 && got.tab_groups[0].id == 1 && got.tab_groups[0].name == L"工作" &&
              got.tab_groups[0].color_rgb == 0x4CC2FF,
          "tab group");
    check(got.active_layout_tab == 1, "active layout tab");
}

// A file without windows[] becomes one window holding the single-window fields.
void ExpectMigratedWindow(const SessionSnapshot& got, const char* label) {
    std::string prefix = std::string(label) + ": ";
    auto check = [&](bool ok, const char* what) { Check(ok, (prefix + what).c_str()); };
    check(got.windows.size() == 1 && got.focused_window == 0, "migrates to one window");
    if (got.windows.size() != 1) return;
    const WindowSessionSnapshot& w = got.windows[0];
    check(SameRect(w.window_rect, got.window_rect) && w.maximized == got.maximized,
          "window[0] rect and maximized");
    check(w.layout.details_panel == got.details_panel &&
              w.layout.details_panel_width == got.details_panel_width &&
              w.layout.sidebar_order == got.sidebar_order,
          "window[0] layout");
    check(w.layout_tabs.size() == got.layout_tabs.size() &&
              w.tab_groups.size() == got.tab_groups.size() &&
              w.active_layout_tab == got.active_layout_tab,
          "window[0] tabs, groups, active tab");
}

WindowSessionSnapshot WindowOf(const SessionSnapshot& s) {
    WindowSessionSnapshot w;
    w.window_rect = s.window_rect;
    w.maximized = s.maximized;
    w.layout.details_panel = s.details_panel;
    w.layout.details_panel_width = s.details_panel_width;
    w.layout_tabs = s.layout_tabs;
    w.tab_groups = s.tab_groups;
    w.active_layout_tab = s.active_layout_tab;
    return w;
}

// Three windows; the focused one (index 1) is SampleSession() and the
// single-window fields mirror it, as the app writes them. windows[0] differs
// in every checked field, so a top-level lookup that hit it would show.
SessionSnapshot SampleThreeWindows() {
    SessionSnapshot s = SampleSession();
    WindowSessionSnapshot recent;
    recent.window_rect = {2100, 140, 3300, 980};  // on a monitor right of the primary
    recent.layout.sidebar_hidden = 4;
    recent.layout.quick_access_hidden = 3;
    recent.layout.starred_expanded = false;
    recent.layout.details_panel_width = 400;
    LayoutTabSnapshot downloads;
    downloads.title = L"下载";
    PaneFolderSnapshot pane;
    pane.path = L"E:\\Downloads";
    downloads.panes = {pane};
    recent.layout_tabs = {downloads};
    recent.identity = {L"\u8BBE\u8BA1 \"\u7A3F\" \\ v2", 3};  // M7c: a typed name that needs escaping
    WindowSessionSnapshot third;
    third.window_rect = {300, 200, 1800, 1100};
    third.maximized = true;
    third.layout.details_panel = true;
    third.layout.details_preview = false;
    third.layout_tabs = {downloads, downloads};
    third.active_layout_tab = 1;
    s.windows = {recent, WindowOf(s), third};
    s.focused_window = 1;
    return s;
}

// ASCII-only C++ wide literal of `text` (one L"..." chunk per line), used to
// regenerate session_window_v7_fixture.inc with PULSE_SESSION_DUMP=1.
std::string ToWideLiteral(const std::wstring& text) {
    std::string out = "L\"";
    size_t column = 0;
    for (wchar_t ch : text) {
        char buf[12];
        if (ch == L'\\' || ch == L'"') std::snprintf(buf, sizeof(buf), "\\%c", static_cast<char>(ch));
        else if (ch == L'\n') std::snprintf(buf, sizeof(buf), "\\n");
        else if (ch >= 0x20 && ch < 0x7F) std::snprintf(buf, sizeof(buf), "%c", static_cast<char>(ch));
        else if (ch < 0xA0) std::snprintf(buf, sizeof(buf), "\\%03o", static_cast<unsigned>(ch));
        else if (ch >= 0xD800 && ch <= 0xDFFF)  // no \u for surrogates; end the chunk after \x
            std::snprintf(buf, sizeof(buf), "\\x%04X\" L\"", static_cast<unsigned>(ch));
        else std::snprintf(buf, sizeof(buf), "\\u%04X", static_cast<unsigned>(ch));
        out += buf;
        column += std::strlen(buf);
        if (ch == L'\n' || column > 90) { out += "\"\n    L\""; column = 0; }
    }
    out += "\"\n";
    return out;
}

// Written by SessionToJson at main 11a62b2 (session version 7) for
// SampleSession(); regenerate only together with a deliberate format change.
const wchar_t kFrozenV7[] =
#include "session_window_v7_fixture.inc"
    ;

int RunSessionHistorySaveTests() {
    auto snapshot = SampleSession();
    snapshot.undo_json.clear();
    snapshot.undo_snapshot = std::make_shared<const std::wstring>(L"[{\"marker\":1}]");
    std::wstring saved, layout, written;
    std::shared_ptr<const std::wstring> undo;
    int writes = 0;
    bool fail = false;
    const auto writer = [&](const std::wstring& json) { ++writes; written = json; return !fail; };
    const auto save = [&](bool force = false) {
        return SaveChangedSessionSnapshot(snapshot, saved, layout, undo, force, writer);
    };
    Check(save() && writes == 1 && save() && writes == 1, "history save: unchanged session skips full write");
    SessionSnapshot parsed;
    Check(ParseSessionJson(written, parsed) && parsed.undo_json == *snapshot.undo_snapshot,
        "history save: shared history survives actual session serialization and parse");
    Check(save(true) && writes == 2, "history save: force writes unchanged state");
    snapshot.maximized = !snapshot.maximized;
    Check(save() && writes == 3, "history save: layout change writes same undo snapshot");
    const auto old = snapshot.undo_snapshot;
    snapshot.undo_snapshot = std::make_shared<const std::wstring>(L"[{\"marker\":2}]");
    Check(save() && writes == 4 && *old == L"[{\"marker\":1}]", "history save: new history identity writes and held payload is immutable");
    snapshot.maximized = !snapshot.maximized;
    fail = true;
    const auto saved_before = saved;
    Check(!save() && writes == 5 && saved == saved_before, "history save: failed write retains saved state");
    fail = false;
    Check(save() && writes == 6 && save() && writes == 6, "history save: failure retries then becomes clean");
    std::printf("history-session-save: %d failed\n", g_failures);
    return g_failures ? 1 : 0;
}

int RunStagingShelfTests() {
    const std::wstring root = L"bench_data\\pulse-shelf-test-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    const auto setup_failed = [](const char* action) {
        std::printf("[FAIL] fixture: %s (Win32 %lu)\n", action, GetLastError());
        return 2;
    };
    if (!CreateDirectoryW(root.c_str(), nullptr)) return setup_failed("create root");
    const std::wstring dest = root + L"\\dest";
    const std::wstring pic = root + L"\\picture.png", cut = root + L"\\cut.txt",
                       extra = root + L"\\extra.txt", now_there = dest + L"\\same.txt",
                       missing = root + L"\\missing.txt";
    struct Fixtures {
        std::wstring root, dest;
        std::vector<std::wstring> files;
        ~Fixtures() {
            for (const auto& file : files) DeleteFileW(file.c_str());
            if (!dest.empty()) RemoveDirectoryW(dest.c_str());
            RemoveDirectoryW(root.c_str());
        }
    } fixture{root, {}, {}};
    if (!CreateDirectoryW(dest.c_str(), nullptr)) return setup_failed("create destination");
    fixture.dest = dest;
    for (const auto* path : {&pic, &cut, &extra, &now_there}) {
        HANDLE h = CreateFileW(path->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return setup_failed("create file");
        fixture.files.push_back(*path);
        CloseHandle(h);
    }

    StagingTray tray;
    TrayItem snippet, file;
    snippet.path = pic;
    snippet.content_kind = 1;
    snippet.owned_snippet = true;
    snippet.display_name = L"Picture";
    snippet.domain = L"example.com";
    snippet.source_label = L"Clipboard";
    file.path = cut;
    Check(tray.CollectRichToShelf(0, {snippet, file}, true) == 2 &&
              tray.batches().size() == 1 && tray.batches()[0].move_intent,
          "shelf: snippet-first intake preserves move intent for its files");
    if (tray.batches().empty() || tray.batches()[0].items.size() < 2) return 1;
    const uint64_t pic_id = tray.batches()[0].items[0].id, cut_id = tray.batches()[0].items[1].id;
    tray.Collect({extra, now_there, missing}, false);

    auto plan = tray.PlanRelease(dest, TrayReleaseMode::Staged);
    Check(plan.copies.item_ids.size() == 2 && plan.moves.item_ids == std::vector{cut_id} &&
              plan.missing == 1 && plan.already_there == 1,
          "shelf: staged release partitions copy and move and omits missing / already-there items");
    plan = tray.PlanRelease(dest, TrayReleaseMode::Move, {pic_id, cut_id});
    Check(plan.copies.item_ids == std::vector{pic_id} && plan.moves.item_ids == std::vector{cut_id},
          "shelf: checked forced move copies snippets and moves regular files only");
    plan = tray.PlanRelease(dest, TrayReleaseMode::Copy, {cut_id});
    Check(plan.copies.item_ids == std::vector{cut_id} && plan.moves.sources.empty(),
          "shelf: checked forced copy overrides the staged move");

    tray.MarkInFlight(91, {cut_id}, true);
    const auto origin = tray.active_shelf_id();
    auto cleared = tray.TakeIdleBatches();
    Check(tray.batches().size() == 1 && tray.batches()[0].items.size() == 1 &&
              tray.batches()[0].items[0].id == cut_id && !tray.RemoveItemById(cut_id),
          "shelf: clear and remove do not discard an active transfer card");
    Check(tray.SaveTempAsNamed(origin) && tray.active_shelf_id() == origin,
          "shelf: saving temporary shelf keeps its identity");
    tray.CompleteTask(91, {cut});
    Check(tray.batches().empty(), "shelf: only a confirmed moved source is consumed");
    const auto temp_id = tray.shelves().front().id;
    tray.SwitchShelf(temp_id);
    tray.Collect({cut}, false);
    Check(tray.RestoreClearedBatches(origin, std::move(cleared)) && tray.active_shelf_id() == temp_id &&
              tray.batches().size() == 1 && tray.batches()[0].items.size() == 1,
          "shelf: clear undo restores rich cards to the original shelf after switching");
    tray.SwitchShelf(origin);
    const bool has_snippet = !tray.batches().empty() && !tray.batches()[0].items.empty();
    Check(has_snippet && tray.batches()[0].items[0].id == pic_id &&
              tray.batches()[0].items[0].source_label == snippet.source_label,
          "shelf: clear undo keeps snippet ownership, labels and stable item ID");

    StagingTray reopened;
    Check(reopened.LoadNamedShelvesFromJson(tray.NamedShelvesToJson()) &&
              reopened.active_shelf_id() == origin && reopened.shelves().size() == 2 &&
              reopened.shelves().front().temp && reopened.shelves().front().batches.empty(),
          "shelf: named round trip restores active named shelf but never temporary items");
    const auto* saved = reopened.FindShelf(origin);
    const auto* saved_item = saved && !saved->batches.empty() && !saved->batches[0].items.empty()
        ? &saved->batches[0].items[0] : nullptr;
    Check(saved_item && IsTraySnippet(*saved_item) && saved_item->owned_snippet &&
              saved_item->display_name == snippet.display_name && saved_item->domain == snippet.domain,
          "shelf: named round trip preserves owned snippet metadata");
    Check(!reopened.LoadNamedShelvesFromJson(LR"({"shelves":[{"id":2},{"id":2}]})") &&
              reopened.shelves().size() == 2 && reopened.active_shelf_id() == origin,
          "shelf: duplicate persisted shelf IDs do not replace working model");

    StagingTray duplicates;
    duplicates.Collect({extra}, false);
    duplicates.Collect({extra}, true);
    const auto copy_plan = duplicates.PlanRelease(dest, TrayReleaseMode::Staged);
    Check(copy_plan.copies.sources.size() == 1 && copy_plan.copies.item_ids.size() == 2 &&
              copy_plan.moves.sources.empty(),
          "shelf: duplicate copy/move cards transfer one source without consuming a copy card");
    const auto other = duplicates.CreateShelf(L"Other");
    duplicates.CollectRichToShelf(other, {TrayItem{.path = extra}}, false);
    const auto original = duplicates.active_shelf_id();
    Check(duplicates.MoveItemsBetweenShelves(original, other, {}) == 0 &&
              duplicates.batches().size() == 2,
          "shelf: moving to an existing duplicate does not silently discard the source card");

    std::printf("staging-shelf: %d failed\n", g_failures);
    return g_failures ? 1 : 0;
}

int RunPinnedStartupTests() {
    auto sample = SampleSession();
    sample.layout_tabs[0].marker_rgb = 0x0078D4;
    sample.layout_tabs[0].marker_from_pin = true;
    WindowSessionSnapshot other;
    other.layout_tabs = sample.layout_tabs;
    other.layout_tabs[0].marker_from_pin = false;
    other.layout_tabs[0].panes.front().path.clear(); // This PC
    sample.windows.resize(1);
    sample.windows[0].layout_tabs = sample.layout_tabs;
    sample.windows.push_back(other);
    SessionSnapshot restored;
    Check(ParseSessionJson(SessionToJson(sample), restored) &&
          restored.layout_tabs.size() == 2 && restored.windows.size() == 2 &&
          restored.windows[1].layout_tabs.size() == 2, "full restore keeps ordinary tabs and windows");
    if (g_failures) return 1;
    auto& tabs = restored.layout_tabs;
    const auto path = tabs[0].panes.front().path;
    RetainPinnedTabs(tabs, {restored.windows[1]});
    Check(tabs.size() == 2 && tabs[0].pinned && tabs[1].pinned &&
          tabs[0].marker_from_pin && !tabs[1].marker_from_pin &&
          tabs[0].marker_rgb == tabs[1].marker_rgb, "fresh launch keeps only pins and distinguishes identical marker colors");
    if (g_failures) return 1;
    Check(EnsureStartupLocation(tabs, L"") == 1 && tabs.size() == 2,
          "This PC activates the matching pin without a duplicate");
    Check(EnsureStartupLocation(tabs, path) == 0 && tabs.size() == 2,
          "an explicit folder activates an existing pin");
    const int active = EnsureStartupLocation(tabs, L"D:\\Home");
    Check(active == 2 && tabs.size() == 3 && !tabs.back().pinned,
          "a different home folder opens after all pins");
    WindowTabs window;
    RestoreWindowTabs(window, tabs, {}, active,
        [](Tab& tab, const std::wstring& folder) { tab.current_path = folder; });
    Check(window.active == 2 && window.items.size() == 3 && window.items[0]->marker_from_pin &&
          !window.items[1]->marker_from_pin && window.items[0]->tab_group == 0 &&
          window.items[2]->ActiveFolder()->current_path == L"D:\\Home",
          "restored live tabs keep order, color origin and active folder");
    Check(CaptureLayoutTab(*window.items[0]).marker_from_pin &&
          !CaptureLayoutTab(*window.items[1]).marker_from_pin, "a second save preserves marker origin");
    std::vector<LayoutTabSnapshot> old;
    Check(ParseLayoutTabs(L"[{\"pinned\":true,\"marker_rgb\":30932,\"panes\":[{\"path\":\"\"}]}]", old) &&
          old.size() == 1 && old.front().marker_from_pin, "legacy pinned dots are treated as pin colors");
    tabs = {sample.layout_tabs[1]};
    RetainPinnedTabs(tabs, {});
    Check(tabs.empty(), "no pins leaves normal fresh startup unchanged");
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--pins-only") == 0) return RunPinnedStartupTests();
    if (argc == 2 && std::strcmp(argv[1], "--staging-shelf-only") == 0) return RunStagingShelfTests();
    if (argc == 2 && std::strcmp(argv[1], "--history-save-only") == 0) return RunSessionHistorySaveTests();
    const SessionSnapshot sample = SampleSession();
    const std::wstring json = SessionToJson(sample);
    wchar_t dump[4]{};
    // PULSE_SESSION_DUMP=1: the writer's output (session_window_v7_fixture.inc);
    // =2: that output parsed and written again.
    if (GetEnvironmentVariableW(L"PULSE_SESSION_DUMP", dump, ARRAYSIZE(dump)) == 1) {
        SessionSnapshot reparsed;
        if (dump[0] == L'2') ParseSessionJson(json, reparsed);
        std::fputs(ToWideLiteral(dump[0] == L'2' ? SessionToJson(reparsed) : json).c_str(), stdout);
        return 0;
    }

    Check(json.find(L"\"version\":9") != std::wstring::npos, "writer emits session version 9");
    Check(json.find(L"\"windows\"") == std::wstring::npos,
          "writer leaves windows[] out when the snapshot has none");
    SessionSnapshot parsed;
    Check(ParseSessionJson(json, parsed), "round-trip JSON parses");
    ExpectSampleWindow(parsed, "round-trip");
    ExpectMigratedWindow(parsed, "round-trip");

    SessionSnapshot frozen;
    Check(ParseSessionJson(kFrozenV7, frozen), "frozen v7 file parses");
    ExpectSampleWindow(frozen, "frozen v7");
    ExpectMigratedWindow(frozen, "frozen v7");
    // The parser normalizes defaults (an empty sidebarOrder becomes the default
    // order), so compare the rewritten forms rather than the raw writer output.
    Check(SessionToJson(frozen) == SessionToJson(parsed),
          "frozen v7 file and the current writer parse to the same state");

    SessionSnapshot empty;
    Check(ParseSessionJson(SessionToJson(SessionSnapshot{}), empty) && empty.layout_tabs.empty() &&
              !empty.maximized,
          "empty session round-trips as an empty window");

    // Version 8: several windows.
    const std::wstring multi = SessionToJson(SampleThreeWindows());
    const size_t windows_at = multi.find(L"\"windows\"");
    Check(windows_at != std::wstring::npos && multi.find(L"\"layoutTabs\"") < windows_at &&
              multi.find(L"\"left\"") < windows_at && multi.find(L"\"activeTab\"") < windows_at,
          "v8: single-window fields come before windows[]");
    SessionSnapshot three;
    Check(ParseSessionJson(multi, three), "v8: three-window JSON parses");
    ExpectSampleWindow(three, "v8 single-window fields");
    Check(three.windows.size() == 3 && three.focused_window == 1, "v8: three windows, focused index 1");
    if (three.windows.size() == 3) {
        const WindowSessionSnapshot& a = three.windows[0];
        const WindowSessionSnapshot& c = three.windows[2];
        Check(SameRect(a.window_rect, RECT{2100, 140, 3300, 980}) && !a.maximized,
              "v8: window 0 rect on the second monitor");
        Check(a.layout.sidebar_hidden == 4 && a.layout.quick_access_hidden == 3 &&
                  !a.layout.starred_expanded && a.layout.details_panel_width == 400,
              "v8: window 0 layout");
        Check(a.layout_tabs.size() == 1 && a.layout_tabs[0].title == L"下载" &&
                  a.layout_tabs[0].panes.size() == 1 &&
                  a.layout_tabs[0].panes[0].path == L"E:\\Downloads",
              "v8: window 0 tab and pane path");
        const WindowSessionSnapshot& b = three.windows[1];
        Check(SameRect(b.window_rect, RECT{120, 80, 1720, 1040}) && b.maximized &&
                  b.layout.details_panel && b.layout.details_panel_width == 360 &&
                  b.layout_tabs.size() == 2 && b.layout_tabs[1].panes.size() == 2 &&
                  b.layout_tabs[1].panes[1].path == L"\\\\nas\\share\\交付" &&
                  b.tab_groups.size() == 1 && b.active_layout_tab == 1,
              "v8: focused window 1 round-trips");
        Check(SameRect(c.window_rect, RECT{300, 200, 1800, 1100}) && c.maximized &&
                  c.layout.details_panel && !c.layout.details_preview &&
                  c.layout_tabs.size() == 2 && c.active_layout_tab == 1,
              "v8: window 2 maximized, layout, two tabs, active tab");
        Check(a.identity.name == L"\u8BBE\u8BA1 \"\u7A3F\" \\ v2" && a.identity.color == 3,
              "v8: a typed window name (quotes, backslash) and its color round-trip");
        Check(b.identity == WindowIdentity{} && c.identity == WindowIdentity{},
              "v8: an automatic name and no color yet round-trip as such");
    }
    // The parser normalizes defaults (empty sidebarOrder), so compare after one pass.
    SessionSnapshot again;
    Check(ParseSessionJson(SessionToJson(three), again) && SessionToJson(again) == SessionToJson(three),
          "v8: parse and write again gives the same file");

    // What a version-7 reader (1.0.53) gets from a v8 file: it ignores
    // windows[], so it sees the single-window fields, i.e. the focused window.
    SessionSnapshot old_reader;
    const size_t tail = multi.find(L",\n  \"focusedWindow\"");
    Check(tail != std::wstring::npos &&
              ParseSessionJson(multi.substr(0, tail) + L"\n}\n", old_reader),
          "v8 without windows[] still parses");
    ExpectSampleWindow(old_reader, "v8 read as v7");

    // quickAccessHidden keeps its version-7 gate (not "current version"), and
    // files before 9 gain the default-hidden library bits (Documents, Music).
    const int qa_defaults = static_cast<int>(kDefaultQuickAccessHiddenMask);
    SessionSnapshot qa7, qa6, qa8, qa9, fresh;
    Check(ParseSessionJson(L"{\"version\":7,\"quickAccessHidden\":5}", qa7) &&
              qa7.quick_access_hidden == (5 | qa_defaults) && qa7.windows.size() == 1 &&
              qa7.windows[0].layout.quick_access_hidden == (5 | qa_defaults),
          "v7 quick-access mask survives the upgrade and hides Documents and Music");
    Check(ParseSessionJson(L"{\"version\":6,\"quickAccessHidden\":5}", qa6) &&
              qa6.quick_access_hidden == qa_defaults,
          "v6 quick-access mask is still dropped (defaults instead)");
    Check(ParseSessionJson(L"{\"version\":8,\"quickAccessHidden\":2,\"windows\":[{\"quickAccessHidden\":3},"
                           L"{\"quickAccessHidden\":0}]}", qa8) &&
              qa8.quick_access_hidden == (2 | qa_defaults) && qa8.windows.size() == 2 &&
              qa8.windows[0].layout.quick_access_hidden == (3 | qa_defaults) &&
              qa8.windows[1].layout.quick_access_hidden == qa_defaults,
          "v8 per-window quick-access masks hide Documents and Music too");
    Check(ParseSessionJson(L"{\"version\":9,\"quickAccessHidden\":5,\"windows\":[{\"quickAccessHidden\":0}]}", qa9) &&
              qa9.quick_access_hidden == 5 && qa9.windows.size() == 1 &&
              qa9.windows[0].layout.quick_access_hidden == 0,
          "v9 masks are kept as written (Documents and Music can be shown)");
    Check(fresh.quick_access_hidden == qa_defaults && WindowLayoutSnapshot{}.quick_access_hidden == qa_defaults &&
              ParseSessionJson(SessionToJson(fresh), qa9) && qa9.quick_access_hidden == qa_defaults,
          "a fresh session hides Documents and Music and keeps that through a save");

    SessionSnapshot bad_windows;
    Check(ParseSessionJson(L"{\"version\":8,\"left\":10,\"right\":20,\"windows\":[1,2]}", bad_windows) &&
              bad_windows.windows.size() == 1 && bad_windows.windows[0].window_rect.right == 20,
          "windows[] without objects falls back to the single window");
    SessionSnapshot wide;
    Check(ParseSessionJson(L"{\"version\":8,\"windows\":[{\"left\":1,\"detailsPanelWidth\":9999}]}", wide) &&
              wide.windows.size() == 1 && wide.windows[0].layout.details_panel_width == 340 &&
              wide.windows[0].layout.details_preview && wide.windows[0].layout.starred_expanded,
          "window with an out-of-range width or missing keys gets the defaults");
    Check(wide.windows.size() == 1 && wide.windows[0].identity == WindowIdentity{},
          "M7c: a window saved before names and colors gets an automatic name and a fresh color");
    SessionSnapshot odd;
    Check(ParseSessionJson(L"{\"version\":8,\"windows\":[{\"windowName\":\"  Work\\t \",\"windowColor\":9,"
                           L"\"tabGroups\":[{\"id\":1,\"name\":\"g\",\"color\":2}]}]}", odd) &&
              odd.windows.size() == 1 && odd.windows[0].identity.name == L"Work" &&
              odd.windows[0].identity.color == -1 && odd.windows[0].tab_groups.size() == 1,
          "M7c: a saved name is trimmed, an unknown color dropped, groups untouched");

    // M7f: closed windows survive a restart (plan §7, at most kSessionClosedWindows).
    {
        SessionSnapshot with_closed = SampleSession();
        WindowSessionSnapshot open_window;
        open_window.window_rect = {5, 6, 705, 506};
        open_window.layout_tabs = with_closed.layout_tabs;
        with_closed.windows.push_back(open_window);
        for (int i = 0; i < 7; ++i) {
            ClosedWindowSessionSnapshot closed;
            closed.name = L"窗口 \"" + std::to_wstring(i) + L"\"";
            closed.window.window_rect = {-1900 + i, 100, -900 + i, 800};  // a screen rect, left monitor
            closed.window.maximized = i == 6;
            closed.window.layout.details_panel = true;
            closed.window.layout.details_panel_width = 300 + i;
            closed.window.layout_tabs = with_closed.layout_tabs;
            closed.window.layout_tabs.resize(1 + static_cast<size_t>(i % 2));
            closed.window.tab_groups = with_closed.tab_groups;
            closed.window.active_layout_tab = i % 2;
            closed.window.identity = {L"Work " + std::to_wstring(i), i % 6};
            with_closed.closed_windows.push_back(closed);
        }
        const std::wstring closed_json = SessionToJson(with_closed);
        Check(closed_json.find(L"\"closedWindows\"") > closed_json.find(L"\"windows\""),
              "M7f: closedWindows[] is written after windows[]");
        SessionSnapshot back;
        Check(ParseSessionJson(closed_json, back), "M7f: a session with closed windows parses");
        Check(back.closed_windows.size() == kSessionClosedWindows,
              "M7f: only the newest five closed windows are kept");
        bool same = back.closed_windows.size() == kSessionClosedWindows;
        for (size_t k = 0; same && k < back.closed_windows.size(); ++k) {
            const ClosedWindowSessionSnapshot& want = with_closed.closed_windows[k + 2];
            const ClosedWindowSessionSnapshot& got = back.closed_windows[k];
            same = got.name == want.name && SameRect(got.window.window_rect, want.window.window_rect) &&
                   got.window.maximized == want.window.maximized &&
                   got.window.layout.details_panel_width == want.window.layout.details_panel_width &&
                   got.window.layout_tabs.size() == want.window.layout_tabs.size() &&
                   got.window.layout_tabs[0].title == want.window.layout_tabs[0].title &&
                   got.window.tab_groups.size() == want.window.tab_groups.size() &&
                   got.window.active_layout_tab == want.window.active_layout_tab &&
                   got.window.identity == want.window.identity;
        }
        Check(same, "M7f: each closed window keeps its name, screen rect, layout, tabs, groups and identity, oldest first");
        Check(back.windows.size() == 1 && SameRect(back.windows[0].window_rect, open_window.window_rect) &&
                  back.windows[0].layout_tabs.size() == open_window.layout_tabs.size(),
              "M7f: windows[] is unaffected by closedWindows[]");
        ExpectSampleWindow(back, "with closedWindows");

        SessionSnapshot no_closed;
        const size_t cut = closed_json.find(L",\n  \"closedWindows\"");
        Check(cut != std::wstring::npos && ParseSessionJson(closed_json.substr(0, cut) + L"\n}\n", no_closed) &&
                  no_closed.closed_windows.empty() && no_closed.windows.size() == 1,
              "M7f: a session without closedWindows[] has no closed windows");
        SessionSnapshot v7;
        Check(ParseSessionJson(kFrozenV7, v7) && v7.closed_windows.empty(),
              "M7f: the frozen v7 file has no closed windows");

        SessionSnapshot empty_tabs;
        Check(ParseSessionJson(L"{\"version\":8,\"closedWindows\":[{\"left\":1,\"closedName\":\"x\"},"
                               L"{\"left\":2,\"closedName\":\"y\",\"layoutTabs\":[{\"title\":\"t\",\"layout\":0,"
                               L"\"panes\":[{\"path\":\"C:\\\\\"}]}]}]}", empty_tabs) &&
                  empty_tabs.closed_windows.size() == 1 && empty_tabs.closed_windows[0].name == L"y" &&
                  empty_tabs.closed_windows[0].window.window_rect.left == 2,
              "M7f: a closed window without tabs is dropped");
        Check(SessionToJson(SampleSession()).find(L"closedWindows") == std::wstring::npos,
              "M7f: no closedWindows[] when nothing was closed");
    }

    {
        // Quick-access layout keys and the display order the sidebar uses.
        using Keys = std::vector<std::wstring>;
        bool names = true;
        for (int i = 0; i < static_cast<int>(BuiltinQuickAccess::Count); ++i)
            names = names && BuiltinQuickAccessFromKey(BuiltinQuickAccessKey(i)) == i;
        Check(names && BuiltinQuickAccessKey(static_cast<int>(BuiltinQuickAccess::Pictures)) ==
                           L"builtin:pictures" &&
                  BuiltinQuickAccessFromKey(L"C:\\builtin") == -1 &&
                  BuiltinQuickAccessFromKey(L"builtin:nope") == -1 &&
                  IsBuiltinQuickAccessKey(BuiltinQuickAccessKey(0)),
              "quick-access link keys round-trip and never look like paths");
        std::vector<SidebarEntry> links(3);
        links[0].builtin = static_cast<int>(BuiltinQuickAccess::Recent);
        links[1].builtin = static_cast<int>(BuiltinQuickAccess::Desktop);
        links[2].builtin = static_cast<int>(BuiltinQuickAccess::Music);
        const uint32_t music_hidden = 1u << static_cast<int>(BuiltinQuickAccess::Music);
        PlacesCatalog places;
        places.persist = false;
        places.quick_access_paths = {L"C:\\a", L"C:\\b"};
        Check(QuickAccessDisplayKeys(links, &places, music_hidden, false) ==
                  Keys{L"builtin:recent", L"builtin:desktop", L"C:\\a", L"C:\\b"},
              "default quick-access order: links, then pins; hidden links drop out");
        places.quick_access_order = {L"C:\\b", L"builtin:music", L"builtin:recent"};
        Check(QuickAccessDisplayKeys(links, &places, music_hidden, true) ==
                  Keys{L"C:\\b", L"builtin:music", L"builtin:recent", L"builtin:desktop", L"C:\\a"},
              "custom quick-access order: saved rows first, missing ones in default places");
        Check(QuickAccessDisplayKeys(links, &places, music_hidden, false) ==
                  Keys{L"C:\\b", L"builtin:recent", L"builtin:desktop", L"C:\\a"},
              "custom quick-access order without the hidden links");
        Check(QuickAccessDisplayKeys(links, nullptr, 0, true) ==
                  Keys{L"builtin:recent", L"builtin:desktop", L"builtin:music"},
              "quick-access order without places lists the links");
    }

    {
        // Details panel collapsible section mask persists across restarts, per window,
        // and distinguishes 0 (all expanded) from older sessions missing the key.
        constexpr uint32_t kCustomMask = (1u << 0) | (1u << 2) | (1u << 4); // 基本信息/标签/其他 folded, 属性/安全 open
        SessionSnapshot s = SampleThreeWindows();
        s.details_collapsed = kCustomMask;
        s.windows[0].layout.details_collapsed = 0u; // all sections expanded
        s.windows[1].layout.details_collapsed = kCustomMask;
        s.windows[2].layout.details_collapsed = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4); // all folded
        SessionSnapshot details_parsed;
        Check(ParseSessionJson(SessionToJson(s), details_parsed) &&
                  details_parsed.details_collapsed == kCustomMask &&
                  details_parsed.windows.size() == 3 &&
                  details_parsed.windows[0].layout.details_collapsed == 0u &&
                  details_parsed.windows[1].layout.details_collapsed == kCustomMask &&
                  details_parsed.windows[2].layout.details_collapsed == 0x1Fu,
              "detailsCollapsed: custom mask, all-expanded (0), and all-collapsed round-trip per window");

        SessionSnapshot v7_defaults;
        Check(ParseSessionJson(kFrozenV7, v7_defaults) &&
                  v7_defaults.details_collapsed == kDefaultDetailsCollapsedMask &&
                  v7_defaults.windows.size() == 1 &&
                  v7_defaults.windows[0].layout.details_collapsed == kDefaultDetailsCollapsedMask,
              "detailsCollapsed: legacy v7 session without key gets default collapsed mask");

        SessionSnapshot bad_mask;
        Check(ParseSessionJson(L"{\"version\":9,\"detailsCollapsed\":-5,\"windows\":[{\"detailsCollapsed\":-1}]}",
                               bad_mask) &&
                  bad_mask.details_collapsed == kDefaultDetailsCollapsedMask &&
                  bad_mask.windows.size() == 1 &&
                  bad_mask.windows[0].layout.details_collapsed == kDefaultDetailsCollapsedMask,
              "detailsCollapsed: negative corrupt mask falls back to default");

        // Toggling a section triggers SaveChangedSessionSnapshot to write the new state.
        std::wstring saved, layout_buf;
        std::shared_ptr<const std::wstring> undo_buf;
        int writes = 0;
        const auto writer = [&](const std::wstring&) { ++writes; return true; };
        Check(SaveChangedSessionSnapshot(s, saved, layout_buf, undo_buf, false, writer) && writes == 1,
              "detailsCollapsed: initial autosave writes");
        s.details_collapsed ^= (1u << 3);
        s.windows[1].layout.details_collapsed ^= (1u << 3);
        Check(SaveChangedSessionSnapshot(s, saved, layout_buf, undo_buf, false, writer) && writes == 2,
              "detailsCollapsed: toggling a details section marks session dirty and saves");
    }

    std::printf("session_window_test: %d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
