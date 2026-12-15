// Drives the real Folder Columns mouse handler on disposable directories.
#ifdef PULSE_WITH_TEST_HOOKS
#include "app_internal.h"
#include "app_column_view.h"
#include "app_navigation.h"
#include "hot_entry_data_dir.h"
#include "../common/path_utils.h"
#include "../ui/ui_renderer.h"
#include "../ui/column_strip_layout.h"
#include <algorithm>
#include <filesystem>
#include <fstream>

namespace pulse {

bool RunColumnStripReturnProbe(AppState& s) {
    namespace fsys = std::filesystem;
    const auto& profile = VerifiedHotEntryDataDirectory();
    if (!s.isolatedTest || profile.empty()) return false;
    const fsys::path fixture{path::StripExtendedPathPrefix(profile)};
    const auto folders = fixture / L"files";
    std::ofstream log{fixture / L"column-return.txt"};
    if (!log) return false;

    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        log << (ok ? "[PASS] " : "[FAIL] ") << label << '\n' << std::flush;
        failures += !ok;
    };
    const auto pump = [&] {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        ProcessPendingResults(s);
        SyncColumnStrips(s);
    };
    const auto until = [&](auto ready) {
        const auto deadline = GetTickCount64() + 6000;
        do {
            pump();
            if (ready()) return true;
            Sleep(12);
        } while (GetTickCount64() < deadline);
        return false;
    };
    const auto at_path = [&](const fsys::path& expected) {
        const auto* tab = ActiveTab(s);
        std::error_code error;
        return tab && !tab->loading && tab->snapshot && fsys::equivalent(tab->current_path, expected, error);
    };
    if (!at_path(folders)) {
        check(false, "initial tab points to the isolated directory");
        return false;
    }
    fsys::path deep = folders;
    for (int i = 0; i < 8; ++i) deep /= L"level-" + std::to_wstring(i);
    if (!fsys::is_directory(deep)) {
        check(false, "disposable nested fixture exists");
        return false;
    }

    const auto window = [&] {
        return D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                           static_cast<float>(s.compositor.Height()));
    };
    const auto geometry = [&](const ui::WindowViewModel& vm) {
        if (!vm.pane_slots.empty())
            return s.renderer.ColumnStripGeometry(vm.pane_slots.front().pane, vm.pane_slots.front().rect);
        const auto w = window();
        return s.renderer.ColumnStripGeometry(vm.pane, s.renderer.ContentRect(w.right, w.bottom));
    };
    const auto strip_view = [](const ui::WindowViewModel& vm) -> const ui::ColumnStripView& {
        return vm.pane_slots.empty() ? vm.pane.column_strip : vm.pane_slots.front().pane.column_strip;
    };
    const auto fitted_root = [&](const ui::WindowViewModel& vm) {
        const auto g = geometry(vm);
        const auto& strip = strip_view(vm);
        return g.active && g.max_scroll_px < .01f && !g.columns.empty() &&
               g.columns.front().id == 0 && !strip.ancestors.empty() &&
               path::EqualInsensitive(path::StripExtendedPathPrefix(strip.ancestors.front().path), folders.root_path().wstring());
    };
    const float fixture_scale = s.scale > 0.0f ? s.scale : 1.0f;
    (void)SetWindowPos(s.hwnd, nullptr, 0, 0, static_cast<int>(1540 * fixture_scale),
        static_cast<int>(810 * fixture_scale), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    auto* tab = ActiveTab(s);
    tab->column_layout = true;
    tab->view_mode = ui::ViewMode::Details;
    tab->column_widths_dip.assign(ui::kColumnStripBodySlot + 1, 120.0f);
    NavigateTo(s, deep.wstring());
    if (!until([&] { return at_path(deep) && geometry(BuildVm(s, false)).max_scroll_px > 1.0f; })) {
        check(false, "deep folder loads with a horizontally overflowing ancestor strip");
        return false;
    }
    check(true, "deep folder loads with a horizontally overflowing ancestor strip");
    POINT click{};
    ui::HitTestResult click_hit;
    bool use_window_input = false;
    int ancestor_id = -1;
    const auto inside = folders.wstring() + L"\\";
    fsys::path destination;
    const bool click_ready = until([&] {
        const auto vm = BuildVm(s, false);
        const auto& strip = strip_view(vm);
        const auto g = geometry(vm);
        const auto w = window();
        const float scale = s.scale > 0.0f ? s.scale : 1.0f;
        const auto bounds = vm.pane_slots.empty() ? s.renderer.ContentRect(w.right, w.bottom) :
                                                  vm.pane_slots.front().rect;
        for (size_t id = 1; id < strip.ancestors.size(); ++id) {
            const auto& ancestor = strip.ancestors[id];
            const auto name = path::StripExtendedPathPrefix(ancestor.path);
            if (name.size() <= inside.size() || _wcsnicmp(name.c_str(), inside.c_str(), inside.size())) continue;
            const auto unanchored = ui::LayoutColumnStrip(bounds, g.viewport.top, id, true, strip.widths_dip, scale);
            if (unanchored.max_scroll_px > .01f || !ancestor.rows || ancestor.rows->empty()) continue;
            const auto shown = std::find_if(g.columns.begin(), g.columns.end(),
                [&](const auto& col) { return col.id == static_cast<int>(id); });
            if (shown == g.columns.end()) {
                // Reproduce being back from the end of a long ancestor strip
                // without relying on the user's window size or current scroll offset.
                const float first = (std::min)(g.max_scroll_px, static_cast<float>(id) * 60.0f * scale);
                ActiveTab(s)->column_strip.scroll_from_right_dip = (g.max_scroll_px - first) / scale;
                return false;
            }
            const auto& slot = *shown;
            const auto relative_left = std::max(0.0f, slot.rect.left - g.viewport.left);
            if (relative_left >= static_cast<float>(id) * 120.0f * scale) continue;
            const fsys::path target{name};
            const float l = std::max(slot.rect.left, g.viewport.left);
            const float r = std::min(slot.rect.right, g.viewport.right);
            if (r - l < 12) continue;
            const int x = static_cast<int>((l + r) * .5f);
            for (int y = static_cast<int>(g.viewport.top + 8); y < static_cast<int>(g.viewport.bottom - 12); y += 4) {
                const auto hit = s.renderer.HitTest(vm, w, static_cast<float>(x), static_cast<float>(y));
                if (hit.region != ui::HitTestResult::ColumnStripRow || hit.sub_index != slot.id) continue;
                click = {x, y};
                click_hit = hit;
                destination = target;
                ancestor_id = slot.id;
                use_window_input = true;
                return true;
            }
            // If focus/DPI on the private desktop prevents a synthetic hit
            // test, still exercise the exact production mouse-down handler
            // on the real renderer slot and row.
            click = {x, static_cast<LONG>(g.viewport.top + 30)};
            click_hit.region = ui::HitTestResult::ColumnStripRow;
            click_hit.pane_index = 0;
            click_hit.sub_index = slot.id;
            click_hit.index = ancestor.highlight_row >= 0 ? ancestor.highlight_row : 0;
            destination = target;
            ancestor_id = slot.id;
            return true;
        }
        return false;
    });
    if (!click_ready) {
        const auto vm = BuildVm(s, false);
        const auto g = geometry(vm);
        log << "[INFO] scale=" << s.scale << " pane=" << window().right
            << " max_scroll=" << g.max_scroll_px << " scroll=" << g.scroll_px << '\n';
        for (const auto& a : strip_view(vm).ancestors)
            log << "[INFO] ancestor rows=" << (a.rows ? a.rows->size() : 0) << '\n';
        check(false, "a visible shallower ancestor whose full strip fits can be clicked");
        return false;
    }
    log << "[INFO] dispatch=" << (use_window_input ? "WM_LBUTTON" : "production-mouse-handler") << '\n';
    if (use_window_input) {
        SendMessageW(s.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(click.x, click.y));
        SendMessageW(s.hwnd, WM_LBUTTONUP, 0, MAKELPARAM(click.x, click.y));
    } else {
        const auto vm = BuildVm(s, false);
        if (!HandleColumnStripMouseDown(s, vm, click_hit, click.x)) {
            check(false, "production handler consumes the visible ancestor click");
            return false;
        }
    }
    const bool arrived = until([&] { return at_path(destination); });
    tab = ActiveTab(s);
    const auto after = BuildVm(s, false);
    const auto returned = geometry(after);
    log << "[INFO] clicked_column=" << ancestor_id
        << " post_click_scroll_max=" << returned.max_scroll_px << '\n';
    check(arrived && tab && tab->column_strip.click_anchor.has_value(),
          "real mouse click navigates to the shallower path and keeps a #623 anchor token");
    check(arrived && fitted_root(after), "drive root and all shallower ancestors are immediately visible");
    if (!arrived) return false;

    SetFocus(s.hwnd);
    SendMessageW(s.hwnd, WM_KEYDOWN, VK_LEFT, 1);
    SendMessageW(s.hwnd, WM_KEYUP, VK_LEFT, 0xC0000001);
    const bool went_up = until([&] { return at_path(destination.parent_path()); });
    check(went_up && !ActiveTab(s)->column_strip.click_anchor && fitted_root(BuildVm(s, false)),
          "keyboard parent navigation does not keep a stale mouse cap");
    if (went_up) {
        GoBack(s);
        const bool went_back = until([&] { return at_path(destination); });
        check(went_back && !ActiveTab(s)->column_strip.click_anchor && fitted_root(BuildVm(s, false)),
              "history navigation returns without reintroducing the stale cap");
    }
    log << "failures=" << failures << '\n';
    return failures == 0;
}

} // namespace pulse
#endif
