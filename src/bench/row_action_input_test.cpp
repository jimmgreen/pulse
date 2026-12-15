#include "../app/app_internal.h"
#include "../app/app_input.h"
#include "../app/context_menu.h"
#include "../app/actions/action_args.h"
#include "../app/session.h"
#include "../app/single_instance_coordinator.h"
#include "../ui/ui_renderer.h"
#include <cstdio>
#include <clocale>
#include <filesystem>
#include <functional>
#include <optional>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int);
void Render(pulse::AppState&);

namespace {
using namespace pulse;
using H = ui::HitTestResult;
int failed = 0, passed = 0, menus = 0;
ULONGLONG started = 0;
std::filesystem::path base, fixture;
bool checkboxes = false;
bool pin_checks = false;
int pin_stage = 0;
void Check(bool value, const char* label) {
    std::printf("[%s] %s\n", value ? "PASS" : "FAIL", label);
    std::fflush(stdout);
    if (value) ++passed; else ++failed;
}
bool Wait(const std::function<bool()>& done, DWORD timeout = 5000) {
    const auto until = GetTickCount64() + timeout;
    do {
        if (done()) return true;
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return false;
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        Sleep(10);
    } while (GetTickCount64() < until);
    return done();
}
void Input(HWND hwnd, UINT message, POINT point) {
    const WPARAM keys = message == WM_LBUTTONDOWN ||
        (message == WM_MOUSEMOVE && GetCapture() == hwnd) ? MK_LBUTTON : 0;
    SendMessageW(hwnd, message, keys, MAKELPARAM(point.x, point.y));
}
void Frame(AppState& s) { Render(s); }
std::optional<POINT> Find(AppState& s, H::Region region, int index = -1,
                          int pane = -1, int sub = -1) {
    const auto vm = BuildVm(s, false);
    const auto bounds = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                                  static_cast<float>(s.compositor.Height()));
    for (int y = 4; y < s.compositor.Height(); y += 4)
        for (int x = 4; x < s.compositor.Width(); x += 4) {
            const auto hit = s.renderer.HitTest(vm, bounds, static_cast<float>(x), static_cast<float>(y));
            if (hit.region == region && (index < 0 || hit.index == index) &&
                (pane < 0 || hit.pane_index == pane) && (sub < 0 || hit.sub_index == sub)) return POINT{x, y};
        }
    return {};
}
bool Ready(app::Tab* tab) { return tab && !tab->loading && tab->snapshot && tab->EntryCount() >= 3; }
void Home(AppState& s, int pane) {
    SendMessageW(s.hwnd, WM_CANCELMODE, 0, 0);
    SwitchTab(s, 0);
    while (s.window_tabs.items.size() > 1) CloseLayoutTab(s, s.window_tabs.items.size() - 1);
    FocusPane(s, PaneAtSlot(s, pane));
    auto* tab = ActiveTab(s);
    if (tab && tab->current_path != fs::NormalizePath(fixture.wstring())) NavigateTo(s, fixture.wstring());
    Check(Wait([&] { return Ready(ActiveTab(s)); }), "real fixture directory snapshot is ready");
    if (auto* active = ActiveTab(s)) {
        active->view_mode = ui::ViewMode::Details;
        active->ClearSelection();
    }
    s.hoverRow = -1; s.hoverPaneIndex = -1;
    Frame(s);
}
std::optional<POINT> HoverAction(AppState& s, H::Region action, int pane, int index = 0) {
    const auto row = Find(s, H::Row, index, pane);
    if (!row) return {};
    Input(s.hwnd, WM_MOUSEMOVE, *row); Frame(s);
    auto point = Find(s, action, index, pane);
    if (point) Input(s.hwnd, WM_MOUSEMOVE, *point);
    Frame(s);
    return point;
}
void Gesture(AppState& s, POINT point, int kind) {
    Input(s.hwnd, WM_LBUTTONDOWN, point);
    if (kind == 1 || kind == 2) Input(s.hwnd, WM_MOUSEMOVE, {-20, -20});
    if (kind == 2) Input(s.hwnd, WM_MOUSEMOVE, point);
    if (kind == 3) ReleaseCapture();
    if (kind == 4) SendMessageW(s.hwnd, WM_CANCELMODE, 0, 0);
    if (kind == 5) {
        NavigateTo(s, (fixture / L"B_Beta").wstring());
        Wait([&] { return ActiveTab(s) && !ActiveTab(s)->loading; });
    }
    if (kind == 6) Input(s.hwnd, WM_MOUSEMOVE, point);
    if (kind == 7) SendMessageW(s.hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
    if (kind == 8) SendMessageW(s.hwnd, WM_ACTIVATE, WA_INACTIVE, 0);
    Frame(s);
    Input(s.hwnd, WM_LBUTTONUP, kind == 1 ? POINT{-20, -20} : point);
}
bool Activates(int kind) { return kind == 0 || kind == 2 || kind == 6; }
void CheckItemBoxes(AppState& s) {
    Home(s, 0);
    auto* tab = ActiveTab(s);
    if (!Ready(tab)) return;
    s.appPrefs.item_checkboxes = true;
    s.appPrefs.single_click_open = false;
    s.appPrefs.hover_select = false;
    s.renderer.SetItemClick(false, 0, true);
    const auto bounds = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
        static_cast<float>(s.compositor.Height()));
    const auto box = [&](int index) -> std::optional<POINT> {
        const auto vm = BuildVm(s, false);
        const auto& pane = vm.pane_slots.front().pane;
        const auto cell = s.renderer.ItemRectInPane(pane, FocusedPaneRect(s), pane.ViewIndex(index));
        const auto middle = static_cast<LONG>((cell.top + cell.bottom) * 0.5f);
        Input(s.hwnd, WM_MOUSEMOVE, {static_cast<LONG>((cell.left + cell.right) * 0.5f), middle});
        Frame(s);
        const auto hovered = BuildVm(s, false);
        const auto rect = s.renderer.ItemCheckRect(pane, cell, 0);
        const bool details = pane.view_mode == ui::ViewMode::Details;
        const LONG y = details ? middle : static_cast<LONG>((rect.top + rect.bottom) * 0.5f);
        const LONG left = details ? static_cast<LONG>(cell.left) : static_cast<LONG>((rect.left + rect.right) * 0.5f);
        const LONG right = details ? static_cast<LONG>(cell.left + 65 * s.scale) : left + 1;
        for (LONG x = left; x < right; ++x) {
            const auto hit = s.renderer.HitTest(hovered, bounds, static_cast<float>(x), static_cast<float>(y));
            if (hit.region != H::RowCheck || hit.index != index) continue;
            Input(s.hwnd, WM_MOUSEMOVE, {x, y});
            return POINT{x, y};
        }
        return {};
    };
    using Mode = ui::ViewMode;
    struct Case { Mode mode; bool wall; };
    for (const auto [mode, wall] : {Case{Mode::Details, false}, Case{Mode::MediumIcons, false},
             Case{Mode::LargeIcons, false}, Case{Mode::ExtraLargeIcons, false}, Case{Mode::LargeIcons, true}}) {
        tab->wall = wall;
        tab->view_mode = mode;
        tab->icon_dip = 0;
        tab->ClearSelection();
        Frame(s);
        std::printf("[CASE] view=%d wall=%d\n", static_cast<int>(mode), tab->wall);
        const auto click = [&](int index, int gesture) {
            const auto point = box(index);
            if (!point) return false;
            Gesture(s, *point, gesture);
            return true;
        };
        Check(click(0, 0) && tab->SelectedCount() == 1 && tab->IsSelected(0), "first checkbox selects its item");
        Check(click(1, 6) && tab->SelectedCount() == 2 && tab->IsSelected(0) && tab->IsSelected(1),
            "second checkbox keeps the first without Ctrl");
        Check(click(2, 1) && tab->SelectedCount() == 2 && !tab->IsSelected(2), "releasing outside cancels");
        Check(click(2, 3) && tab->SelectedCount() == 2 && !tab->IsSelected(2), "losing capture cancels");
        Check(click(0, 2) && tab->SelectedCount() == 1 && tab->IsSelected(1),
            "moving out and back toggles only the original checkbox");
        s.appPrefs.single_click_open = s.appPrefs.hover_select = true;
        s.renderer.SetItemClick(true, 0, true);
        const auto point = box(0);
        if (point) Gesture(s, *point, 0);
        const bool still_box = point && s.renderer.HitTest(BuildVm(s, false), bounds,
            static_cast<float>(point->x), static_cast<float>(point->y)).region == H::RowCheck;
        Check(still_box && tab->SelectedCount() == 2 && !TickHoverSelect(s, s.ctxHoverSince + 600),
            "hover after clicking keeps both checks and the same hit target");
        if (still_box) Gesture(s, *point, 0);
        Check(still_box && tab->SelectedCount() == 1 && tab->IsSelected(1),
            "second click without motion removes only that check in single-click mode");
        s.appPrefs.single_click_open = s.appPrefs.hover_select = false;
        s.renderer.SetItemClick(false, 0, true);
    }
}
void CheckPinActions(AppState& s) {
    auto& tabs = s.window_tabs;
    OpenTabAt(s, fixture.wstring());
    auto* first = tabs.items[tabs.active].get();
    const auto command = [&](int cmd) {
        return s.tabs.RunTabCommand(tabs, static_cast<int>(tabs.active), cmd);
    };
    Check(command(app::CmdTabPin) && tabs.items.front().get() == first &&
          first->pinned && first->marker_from_pin && first->marker_rgb,
          "pin command moves the active tab and assigns an automatic dot");
    const auto automatic = first->marker_rgb;
    Check(command(app::CmdTabPin) && !first->pinned && !first->marker_rgb && !first->marker_from_pin,
          "unpin clears the automatic dot");
    Check(command(app::CmdTabColorBase + 3) && command(app::CmdTabPin) && command(app::CmdTabPin) &&
          !first->pinned && first->marker_rgb == app::TabController::Palette()[3],
          "a manual dot chosen before pinning survives unpin");
    command(app::CmdTabColorNone);
    command(app::CmdTabPin);
    int color = 0;
    while (color < 8 && app::TabController::Palette()[color] != first->marker_rgb) ++color;
    Check(automatic && color < 8 && command(app::CmdTabColorBase + color) &&
          command(app::CmdTabPin) && !first->pinned && first->marker_rgb && !first->marker_from_pin,
          "choosing the same color explicitly while pinned preserves it");
    Check(command(app::CmdTabPin) && command(app::CmdTabColorNone) &&
          command(app::CmdTabPin) && !first->marker_rgb && !first->marker_from_pin,
          "removing a marker while pinned keeps the dot off");
    auto args = json::Value::Object();
    args.set("tab", static_cast<uint64_t>(tabs.active + 1));
    const auto pin = app::actions::RunWithArgs(s, "tab.pin", args);
    const auto original = first->marker_rgb;
    args.set("tab", static_cast<uint64_t>(tabs.active + 1));
    args.set("color", "blue");
    const auto paint = app::actions::RunWithArgs(s, "tab.color", args);
    Check(pin.ok && paint.ok && first->pinned && !first->marker_from_pin,
          "color command replaces the pin marker");
    if (paint.undo) paint.undo(s);
    Check(first->marker_from_pin && first->marker_rgb == original,
          "undo color restores automatic marker ownership");
    if (pin.undo) pin.undo(s);
    Check(!first->pinned && !first->marker_rgb && !first->marker_from_pin,
          "undo pin after undo color leaves no marker");
}
void CheckPinRestart(AppState& s) {
    const bool isolated = s.isolatedTest && s.isolatedTestPersist &&
        std::filesystem::path(app::GetPulseDataDir()) == base / L"profile";
    Check(isolated, "persistent pin test uses its own directory");
    if (!isolated) return;
    auto& tabs = s.window_tabs;
    const auto a = (fixture / L"A_Alpha").wstring();
    const auto b = (fixture / L"B_Beta").wstring();
    const auto home = (fixture / L"C_Gamma").wstring();
    const auto pin = [&](int i) { return s.tabs.RunTabCommand(tabs, i, app::CmdTabPin); };
    auto check_saved = [&](size_t pins) {
        // No message pump or close here: the pin itself must enqueue a snapshot.
        const auto end = GetTickCount64() + 2000;
        do {
            app::SessionSnapshot parsed;
            if (app::LoadSession(parsed) && parsed.layout_tabs.size() == tabs.items.size() &&
                static_cast<size_t>(std::count_if(parsed.layout_tabs.begin(), parsed.layout_tabs.end(),
                    [](const auto& tab) { return tab.pinned; })) == pins) return true;
            Sleep(20);
        } while (GetTickCount64() < end);
        return false;
    };
    if (pin_stage == 1) {
        s.appPrefs.startup_open = 0;
        s.appPrefs.home_folder = home;
        OpenTabAt(s, a);
        Check(pin(static_cast<int>(tabs.active)) && check_saved(1), "first pin saved before autosave or shutdown");
        OpenTabAt(s, b);
        Check(s.tabs.RunTabCommand(tabs, static_cast<int>(tabs.active), app::CmdTabColorBase + 5) &&
              pin(static_cast<int>(tabs.active)) && check_saved(2), "second, manually colored pin saved");
    } else if (pin_stage == 2 || pin_stage == 3) {
        const bool found = tabs.items.size() == 3 && tabs.items[0]->pinned && tabs.items[1]->pinned &&
            tabs.items[0]->ActiveFolder()->current_path == fs::NormalizePath(a) &&
            tabs.items[1]->ActiveFolder()->current_path == fs::NormalizePath(b) &&
            tabs.items[0]->marker_from_pin && !tabs.items[1]->marker_from_pin && !tabs.items[2]->pinned;
        Check(found, "restart restored pinned folders, order and marker origin");
        if (!found) return;
        if (pin_stage == 2) {
            Check(s.appPrefs.startup_open == 0 && tabs.active == 1, "restore-last-tabs retains active tab");
            s.appPrefs.startup_open = 1;
            Check(s.appPrefs.Save(), "switch isolated profile to default-location startup");
        } else {
            Check(s.appPrefs.startup_open == 1 && tabs.active == 2 &&
                  ActiveTab(s)->current_path == fs::NormalizePath(home),
                  "fresh startup adds and selects home after the pins");
            Check(pin(1) && pin(0) && check_saved(0) && tabs.items[0]->marker_rgb == 0 &&
                  tabs.items[1]->marker_rgb == app::TabController::Palette()[5],
                  "unpin after restart removes only the automatic dot and saves immediately");
        }
    } else {
        Check(tabs.items.size() == 1 && !tabs.items.front()->pinned &&
              ActiveTab(s)->current_path == fs::NormalizePath(home),
              "unpin persists through another restart without stale tabs");
    }
}
void CALLBACK CloseMenu(HWND, UINT, UINT_PTR, DWORD) {
    EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM) -> BOOL {
        wchar_t cls[100]{}; GetClassNameW(hwnd, cls, 100);
        if (wcscmp(cls, L"PulseFluentMenu") == 0 && IsWindowVisible(hwnd)) {
            ++menus; PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
        }
        return TRUE;
    }, 0);
}
void Exercise(AppState& s) {
    if (pin_stage) { CheckPinRestart(s); return; }
    Check(s.isolatedTest && !s.isolatedTestPersist, "real Pulse window uses isolated nonpersistent configuration");
    s.appPrefs.show_hints = false;
    s.renderer.SetRowActions(7);
    SetWindowPos(s.hwnd, nullptr, 20, 20, 1500, 850, SWP_NOZORDER | SWP_NOACTIVATE);
    if (checkboxes) { CheckItemBoxes(s); return; }
    if (pin_checks) { CheckPinActions(s); return; }
    ApplyLayoutPreset(s, app::LayoutPreset::TwoVertical);
    for (int pane = 0; pane < 2; ++pane) {
        FocusPane(s, PaneAtSlot(s, pane)); NavigateTo(s, fixture.wstring());
        Check(Wait([&] { return Ready(ActiveTab(s)); }), "split pane loads real directory");
    }
    for (int pane = 0; pane < 2; ++pane) for (int kind = 0; kind < 9; ++kind) {
        Home(s, pane);
        auto* tab = ActiveTab(s);
        const auto target = EntryFullPath(*tab, 0);
        if (kind == 0) tab->SelectOnly(0);
        if (kind == 6) tab->SelectIndices({0, 1});
        const auto point = HoverAction(s, H::RowNewTab, pane);
        std::printf("[CASE] new-tab pane=%d gesture=%d\n", pane, kind);
        Check(point.has_value(), "painted row new-tab has a real hit target");
        if (!point) continue;
        const auto before = s.window_tabs.items.size();
        Gesture(s, *point, kind);
        const bool opened = s.window_tabs.items.size() == before + 1 && ActiveTab(s)->current_path == target;
        Check(opened == Activates(kind) && s.window_tabs.items.size() == before + (Activates(kind) ? 1 : 0),
              "row new-tab release activates exactly once or cancels as specified");
        const auto after = s.window_tabs.items.size();
        Input(s.hwnd, WM_LBUTTONUP, *point);
        Check(s.window_tabs.items.size() == after, "extra release never opens another tab");
    }
    for (const auto action : {H::RowMore, H::RowStar}) for (int kind : {0, 1, 2, 3, 5, 6}) {
        Home(s, 1);
        auto* tab = ActiveTab(s);
        if (kind == 6) tab->SelectOnly(1);
        const auto path = EntryFullPath(*tab, 0);
        const bool starred = s.places.IsStarred(path);
        const auto point = HoverAction(s, action, 1);
        std::printf("[CASE] action=%d gesture=%d\n", static_cast<int>(action), kind);
        Check(point.has_value(), "hover-only row action has a real hit target");
        if (!point) continue;
        menus = 0;
        const auto timer = SetTimer(nullptr, 0, 30, CloseMenu);
        Gesture(s, *point, kind);
        KillTimer(nullptr, timer);
        const bool changed = action == H::RowMore ? menus > 0 : s.places.IsStarred(path) != starred;
        Check(changed == Activates(kind), "row More opens actual menu / Star changes actual place only on valid release");
    }
    for (const UINT dpi : {96u, 144u, 192u}) {
        Home(s, 1);
        RECT rect{20, 20, 20 + static_cast<LONG>(1100 * dpi / 96), 20 + static_cast<LONG>(650 * dpi / 96)};
        SendMessageW(s.hwnd, WM_DPICHANGED, MAKEWPARAM(dpi, dpi), reinterpret_cast<LPARAM>(&rect));
        s.darkMode = dpi != 144;
        Frame(s);
        const auto point = HoverAction(s, H::RowNewTab, 1);
        Check(point.has_value(), "new-tab remains reachable at 100/150/200 percent DPI");
        if (!point) continue;
        const auto before = s.window_tabs.items.size();
        Input(s.hwnd, WM_LBUTTONDOWN, *point);
        const bool was_shot = s.shot.active;
        s.shot.active = true;
        SetEnvironmentVariableW(L"PULSE_TEST_HIDDEN_SHOT", L"1");
        Frame(s);
        const auto image = base / (L"pressed-" + std::to_wstring(dpi) + L".png");
        Check(s.compositor.SaveSnapshot(image.c_str()), "actual pressed-state compositor snapshot saved");
        s.shot.active = was_shot;
        SetEnvironmentVariableW(L"PULSE_TEST_HIDDEN_SHOT", nullptr);
        Input(s.hwnd, WM_LBUTTONUP, *point);
        Check(s.window_tabs.items.size() == before + 1, "DPI/theme case opens one real tab on release");
    }
    {
        RECT rect{20, 20, 1520, 870};
        SendMessageW(s.hwnd, WM_DPICHANGED, MAKEWPARAM(96, 96), reinterpret_cast<LPARAM>(&rect));
    }
    Home(s, 0);
    ops::OpRequest req; req.type = ops::OpType::CreateFolder;
    req.sources = {(fixture / L"UndoFixture").wstring()};
    const auto task = s.ops.Submit(req);
    Check(task && Wait([&] { return !s.ops.HasPendingOperations() && std::filesystem::exists(fixture / L"UndoFixture"); }),
          "real folder creation produces an undoable operation");
    NavigateTo(s, (fixture / L"A_Alpha").wstring());
    Wait([&] { return ActiveTab(s) && !ActiveTab(s)->loading; });
    s.undoHistoryOpen = true; s.undoHistoryOffset = 0; Frame(s);
    auto row = Find(s, H::UndoHistoryRow, 0);
    Check(row.has_value(), "actual undo-history row exists");
    if (row) {
        Input(s.hwnd, WM_MOUSEMOVE, *row); Frame(s);
        const auto locate = Find(s, H::UndoHistoryRow, 0, -1, 1);
        Check(locate.has_value(), "history locate sub-button exists for elsewhere operation");
        if (locate) {
            const auto undo_other = Find(s, H::UndoHistoryRow, 0, -1, 0);
            if (undo_other) {
                Input(s.hwnd, WM_LBUTTONDOWN, *locate);
                Input(s.hwnd, WM_LBUTTONUP, *undo_other);
                Check(s.undoHistoryOpen && std::filesystem::exists(fixture / L"UndoFixture") &&
                      ActiveTab(s)->current_path == fs::NormalizePath((fixture / L"A_Alpha").wstring()),
                      "history locate press and undo release activate neither sub-button");
            }
            Input(s.hwnd, WM_MOUSEMOVE, *row); Frame(s);
            Gesture(s, *locate, 0);
            Check(!s.undoHistoryOpen && ActiveTab(s)->current_path == fs::NormalizePath(fixture.wstring()),
                  "history locate release navigates to actual operation folder");
        }
        Check(Wait([&] { return ActiveTab(s) && !ActiveTab(s)->loading; }),
              "locate navigation settles before next history gesture");
        s.undoHistoryOpen = true; Frame(s);
        row = Find(s, H::UndoHistoryRow, 0);
        if (row) { Input(s.hwnd, WM_MOUSEMOVE, *row); Frame(s); }
        const auto undo = Find(s, H::UndoHistoryRow, 0, -1, 0);
        Check(undo.has_value(), "history undo sub-button exists");
        if (undo) {
            Gesture(s, *undo, 1);
            Check(std::filesystem::exists(fixture / L"UndoFixture"), "history outside release does not undo");
            if (row) Input(s.hwnd, WM_MOUSEMOVE, *row);
            Frame(s);
            Gesture(s, *undo, 2);
            const auto progress_before_wait = s.ops.HistoryProgress();
            std::printf("[UNDO] pending=%d busy=%d sequence=%llu\n",
                        s.ops.HasPendingOperations(), progress_before_wait.busy,
                        static_cast<unsigned long long>(progress_before_wait.completed_sequence));
            Check(Wait([&] { return !std::filesystem::exists(fixture / L"UndoFixture"); }, 10000),
                  "history undo after reentry removes the real test folder");
            const auto status = s.ops.Status();
            std::printf("[UNDO_STATUS] type=%d phase=%d active=%d pause=%d authorization=%d wait=%d error=%ls item=%ls\n",
                        static_cast<int>(status.type), static_cast<int>(status.phase), status.active,
                        status.pause_requested, static_cast<int>(status.authorization), static_cast<int>(status.wait_reason),
                        status.last_error.c_str(), status.current_item.c_str());
            const auto progress = s.ops.HistoryProgress();
            std::printf("[UNDO] completed=%llu steps=%zu success=%d busy=%d\n",
                        static_cast<unsigned long long>(progress.completed_sequence), progress.completed_steps,
                        progress.completed_success, progress.busy);
        }
    }
    s.undoHistoryOpen = false;
    // Keep the recycle failure above visible, then exercise an independent
    // history operation without recycling or changing the user's files.
    if (s.ops.HasPendingOperations()) s.ops.CancelCurrent();
    Check(Wait([&] { return !s.ops.HasPendingOperations() && !s.ops.HistoryProgress().busy; }),
          "previous history operation settles before independent rename case");
    const auto rename_before = fixture / L"RenameBefore";
    const auto rename_after = fixture / L"RenameAfter";
    std::filesystem::create_directory(rename_before);
    ops::OpRequest rename; rename.type = ops::OpType::Rename;
    rename.sources = {rename_before.wstring()}; rename.new_name = L"RenameAfter";
    const auto rename_task = s.ops.Submit(rename);
    Check(rename_task && Wait([&] { return !s.ops.HasPendingOperations() &&
          std::filesystem::exists(rename_after) && !std::filesystem::exists(rename_before); }),
          "real rename produces an independent undoable operation");
    for (const bool redo : {false, true}) {
        const auto prior_sequence = s.ops.HistoryProgress().completed_sequence;
        const bool prior_state = std::filesystem::exists(redo ? rename_before : rename_after) &&
                                 !std::filesystem::exists(redo ? rename_after : rename_before);
        s.undoHistoryOpen = true; Frame(s);
        const auto history_row = Find(s, H::UndoHistoryRow, 0);
        if (history_row) { Input(s.hwnd, WM_MOUSEMOVE, *history_row); Frame(s); }
        const auto action = Find(s, H::UndoHistoryRow, 0, -1, 0);
        Check(action.has_value(), "rename history undo/redo button is reachable");
        if (action) Gesture(s, *action, redo ? 0 : 2);
        Check(Wait([&] { return prior_state && !s.ops.HasPendingOperations() && !s.ops.HistoryProgress().busy &&
              s.ops.HistoryProgress().completed_sequence > prior_sequence &&
              std::filesystem::exists(redo ? rename_after : rename_before) &&
              !std::filesystem::exists(redo ? rename_before : rename_after); }),
              redo ? "history redo restores real renamed directory" : "history undo restores real original directory");
    }
    s.undoHistoryOpen = false; Home(s, 0);
    while (s.window_tabs.items.size() < 20) s.window_tabs.NewTab(fixture.wstring());
    SwitchTab(s, 0); Frame(s);
    for (int kind : {0, 2}) {
        s.hoverRegion = 0; s.hoverControlIndex = -1;
        auto point = Find(s, H::Tab, 1);
        Check(point.has_value(), "crowded inactive tab is reachable");
        if (!point) continue;
        Input(s.hwnd, WM_MOUSEMOVE, *point); Frame(s);
        auto close = Find(s, H::TabClose, 1);
        Check(close.has_value(), "crowded inactive tab close appears on hover");
        if (!close) continue;
        const auto before = s.window_tabs.items.size();
        Gesture(s, *close, kind);
        Check(s.window_tabs.items.size() == before - 1, "existing TabClose preservation still works");
    }
}
void CALLBACK Probe(HWND, UINT, UINT_PTR timer, DWORD) {
    HWND window = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND candidate, LPARAM ctx) -> BOOL {
        wchar_t name[100]{}; GetClassNameW(candidate, name, 100);
        if (wcscmp(name, app::SingleInstanceCoordinator::WindowClassName()) == 0) {
            *reinterpret_cast<HWND*>(ctx) = candidate; return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&window));
    auto* s = window ? GetAppState(window) : nullptr;
    if (s && s->startupComplete && s->first_present_reported) {
        KillTimer(nullptr, timer); Exercise(*s);
        std::printf("ROW_ACTION_RESULT pass=%d fail=%d\n", passed, failed); std::fflush(stdout);
        if (IsWindow(window)) DestroyWindow(window);
        PostQuitMessage(failed ? 1 : 0);
    } else if (GetTickCount64() - started > 30000) {
        KillTimer(nullptr, timer); Check(false, "real Pulse startup within timeout"); PostQuitMessage(2);
    }
}
}
LONG CALLBACK DiagnosticException(EXCEPTION_POINTERS* info) {
    const auto code = info->ExceptionRecord->ExceptionCode;
    if (code != 0x406D1388 && code != 0x80000003) {
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(info->ExceptionRecord->ExceptionAddress), &module);
        wchar_t name[MAX_PATH]{}; GetModuleFileNameW(module, name, MAX_PATH);
        std::printf("[EXCEPTION] code=%08lx module=%ls offset=%llx\n", code, name,
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress) -
                                            reinterpret_cast<uintptr_t>(module)));
        std::fflush(stdout);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
int wmain() {
    std::setlocale(LC_ALL, ".UTF8");
    AddVectoredExceptionHandler(1, DiagnosticException);
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    wchar_t output[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"PULSE_TEST_ROW_CHECKS", output, MAX_PATH);
    if (length >= MAX_PATH) return 2;
    checkboxes = length != 0;
    if (!checkboxes) {
        const DWORD pins = GetEnvironmentVariableW(L"PULSE_TEST_ROW_PINS", output, MAX_PATH);
        if (pins >= MAX_PATH) return 2;
        pin_checks = pins != 0;
    }
    base = (checkboxes || pin_checks) ? std::filesystem::path(output) :
        std::filesystem::current_path() / L"bench_data" / L"row-action-click-20261125";
    if (pin_checks) {
        wchar_t stage[4]{};
        if (GetEnvironmentVariableW(L"PULSE_TEST_ROW_PIN_STAGE", stage, ARRAYSIZE(stage))) {
            if (stage[0] < L'1' || stage[0] > L'4' || stage[1] || !base.is_absolute()) return 2;
            pin_stage = stage[0] - L'0';
            SetEnvironmentVariableW(L"PULSE_TEST_PERSIST", L"1");
        }
    }
    if (!pin_stage) base /= L"run-" + std::to_wstring(GetCurrentProcessId());
    fixture = base / L"files";
    if (checkboxes) {
        std::filesystem::create_directories(fixture);
        for (const auto* name : {L"jade.jpg", L"mist.jpg", L"violet.jpg"})
            std::filesystem::copy_file(std::filesystem::path(L"assets/folder-cards") / name, fixture / name);
    } else {
        for (const auto* name : {L"A_Alpha", L"B_Beta", L"C_Gamma"}) std::filesystem::create_directories(fixture / name);
    }
    std::filesystem::create_directories(base / L"profile");
    SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", (base / L"profile").c_str());
    SetEnvironmentVariableW(L"LOCALAPPDATA", (base / L"profile").c_str());
    SetEnvironmentVariableW(L"APPDATA", (base / L"profile").c_str());
    const auto desktop_name = L"PulseRowActions-" + std::to_wstring(GetCurrentProcessId());
    const auto desktop = CreateDesktopW(desktop_name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop || !SetThreadDesktop(desktop)) { Check(false, "isolated desktop creation"); return 2; }
    std::printf("[INFO] full production Pulse window on private desktop; real filesystem; no desktop switch or physical input\n");
    started = GetTickCount64(); SetTimer(nullptr, 0, 50, Probe);
    return wWinMain(GetModuleHandleW(nullptr), nullptr, GetCommandLineW(), SW_SHOWNOACTIVATE);
}
