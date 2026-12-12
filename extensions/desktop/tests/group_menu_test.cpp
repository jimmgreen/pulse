#include "host/render/liquid_dock_bar.h"
#include "host/overlays/desktop_overlays.h"
#include <cstdio>
#include <set>
using namespace pulse::desktop;
namespace pulse::desktop::overlays {
struct DesktopGroupMenuTestPeer {
    static int Run() {
        int count = 0, failed = 0;
        auto check = [&](bool ok, const char* label) {
            ++count; failed += !ok;
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        };
        DesktopOverlayController overlay;
        overlay.menu_spec_.target_kind = ContextMenuTargetKind::GroupHeader;
        for (bool tabbed : {false,true}) for (int mode = 0; mode < 4; ++mode) {
            overlay.menu_spec_.group_tabbed = tabbed;
            overlay.menu_spec_.group_view_mode = static_cast<model::GroupViewMode>(mode);
            overlay.BuildMenuRows({});
            int detaches = 0, selected = 0;
            std::set<std::string> commands;
            bool labels = true, checked_mode = false;
            for (const auto& row : overlay.menu_rows_) {
                if (row.command_id == "group-detach-tab") ++detaches;
                if (row.command_id != "sub:group-view") continue;
                for (const auto& option : row.submenu_rows) {
                    commands.insert(option.command_id);
                    labels &= !option.label.empty();
                    selected += option.checked;
                    if (option.checked) checked_mode = option.command_id == "group-view:" + std::to_string(mode);
                }
            }
            check(commands.size() == 4 && commands.contains("group-view:0") && commands.contains("group-view:3") && labels,
                  "view submenu exposes four distinct localized commands");
            check(selected == 1 && checked_mode, "only current group view mode is checked");
            check(detaches == (tabbed ? 1 : 0), "detach command appears only for a tabbed group");
        }
        overlay.menu_spec_.group_material = model::CardMaterial::LiquidGlass;
        overlay.BuildMenuRows({});
        bool found_liquid = false;
        int mat_checked = 0;
        for (const auto& row : overlay.menu_rows_) {
            if (row.command_id != "sub:group-mat") continue;
            for (const auto& opt : row.submenu_rows) {
                mat_checked += opt.checked;
                if (opt.command_id == "mat-liquid" && opt.checked) found_liquid = true;
            }
        }
        check(found_liquid && mat_checked == 1, "group material submenu exposes and checks mat-liquid");
        auto has = [&](std::string_view id, bool checked = false) {
            for (const auto& row : overlay.menu_rows_) {
                if (row.command_id == id && !row.label.empty() && (!checked || row.checked)) return true;
                for (const auto& child : row.submenu_rows)
                    if (child.command_id == id && !child.label.empty() && (!checked || child.checked)) return true;
            }
            return false;
        };
        check(has("advanced-rule"), "advanced rules accessible from a normal group");
        overlay.menu_spec_ = {};
        auto& spec = overlay.menu_spec_;
        spec.target_kind = ContextMenuTargetKind::BlankDesktop;
        spec.layout_names = {L"Office", L"Home"};
        spec.project_names = {L"Design"};
        spec.quick_access_hotkey = true;
        spec.active_profile = L"Home";
        spec.remember_layout = true;
        overlay.BuildMenuRows({});
        check(has("profile-save") && has("profile-switch:1", true) && has("profile-remember", true) &&
              has("profile-update") && has("profile-delete"), "active layout and monitor binding are visible");
        check(has("look-clean") && has("look-glass") && has("look-soft", true), "appearance presets and active acrylic");
        check(has("quick-open") && has("quick-toggle", true) && has("quick-project:0"), "desktop shortcut and named project");
        spec.target_kind = ContextMenuTargetKind::DockBar;
        spec.dock_item_index = -1;
        overlay.BuildMenuRows({});
        check(has("quick-project:0"), "project can also be opened from the dock background");
        model::BeautifySettings present;
        present.active_scene = model::DesktopScene::Present;
        overlay.BuildMenuRows(present);
        check(!has("quick-project:0") && !has("quick-open"), "presenting conceals project names and quick access");
        spec.dock_item_index = 0;
        spec.dock_item_kind = static_cast<uint8_t>(render::DockBarItemKind::App);
        spec.dock_item_window_count = 15;
        overlay.BuildMenuRows({});
        check(has("dock-all-windows"), "all-windows action is available on a crowded running app");
        std::printf("Group menu: %d cases, %d failures\n",count,failed);
        return failed ? 1 : 0;
    }
};
}
int main() { return overlays::DesktopGroupMenuTestPeer::Run(); }
