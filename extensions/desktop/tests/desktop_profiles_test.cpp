#include "host/desktop_layout_profiles.h"

#include <cstdio>

namespace {
using namespace pulse::desktop;

int failures = 0;

void Check(bool ok, const char* name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}

model::MonitorWorkArea Screen(std::wstring name, int x, bool primary) {
    model::MonitorWorkArea m;
    m.device_name = std::move(name);
    m.bounds = {x, 0, 1920, 1080};
    m.work_area = {x, 0, 1920, 1040};
    m.primary = primary;
    return m;
}

void SaveAndRestore() {
    model::DesktopModelState state;
    state.monitors = {Screen(L"Panel", 0, true)};
    state.settings.dock_pinned_paths = {L"original-dock"};
    state.projects.push_back({L"Project", {L"project-only.txt"}});
    state.todos.push_back({L"private-todo", false});
    auto& group = state.groups.emplace_back();
    group.id = "documents";
    group.title = L"文稿";
    group.x = 192;
    group.rule.extensions = {L".txt"};
    group.manual_order = {L"report.txt"};
    auto& tile = state.tiles.emplace_back();
    tile.id = "desk-tile";
    tile.free_placed = true;
    tile.title = L"Desk";
    tile.x = 360;
    tile.y = 184;
    auto& file = state.items.emplace_back();
    file.path = L"\\\\offline.example\\share\\Report.txt";
    file.name = L"volatile-metadata";
    file.tag_id = L"red";
    file.loose_pos = {24, 32};
    file.pinned_group_id = "documents";
    state.items.emplace_back().path = L"gone.txt";
    auto& mapped = state.items.emplace_back();
    mapped.path = L"mapped-child";
    mapped.mapped_owner_group_id = "documents";
    mapped.tag_id = L"keep-on-file";
    const bool saved = SaveLayoutProfile(state, L"  Office  ");
    Check(saved && state.layout_profiles.size() == 1 && state.active_layout_profile == L"Office",
          "Saving a named profile trims its name and selects it");
    if (!saved || state.layout_profiles.empty()) return;
    const auto json = state.layout_profiles.front().snapshot_json;
    model::DesktopModelState snapshot;
    Check(model::DeserializeModelStateJson(json, snapshot, true) && snapshot.items.size() == 2 &&
              json.find("layout_profiles") == std::string::npos && json.find("active_layout_profile") == std::string::npos &&
              json.find("projects") == std::string::npos && json.find("settings") == std::string::npos &&
              json.find("private-todo") == std::string::npos && json.find("volatile-metadata") == std::string::npos &&
              json.find("mapped-child") == std::string::npos,
          "Compact snapshot excludes profile nesting, preferences, projects, mapped children and item metadata");
    Check(!SaveLayoutProfile(state, L"office") && state.layout_profiles.size() == 1 &&
              state.layout_profiles.front().snapshot_json == json,
          "A duplicate name cannot silently replace an existing profile");

    state.items.resize(1);
    state.items[0].path = L"\\\\offline.example\\share\\report.txt";
    state.items[0].loose_pos = {120, 190};
    state.items[0].tag_id = L"blue";
    state.items[0].pinned_group_id.clear();
    auto& fresh = state.items.emplace_back();
    fresh.path = L"new.txt";
    fresh.loose_pos = {440, 512};
    fresh.pinned_group_id = "new-only-group";
    auto& app = state.items.emplace_back();
    app.path = L"new-app.lnk";
    app.pinned_group_id = model::kAppsTileGroupId;
    state.groups[0].x = 808;
    state.tiles[0].x = 16;
    state.settings.dock_pinned_paths = {L"current-dock"};
    state.projects[0].paths.push_back(L"current.txt");
    state.quick_access_hotkey = false;
    state.todos[0].done = true;
    state.video_wallpaper.source_path = L"current.mp4";
    Check(SaveLayoutProfile(state, L"移动") && RememberLayoutProfile(state, L"Office", true),
          "A second layout can coexist with an explicit monitor binding");
    model::DesktopModelState live;
    const auto persisted = model::SerializeModelStateJson(state);
    const bool restored = model::DeserializeModelStateJson(persisted, live);
    Check(restored && live.layout_profiles.size() == 2 && live.active_layout_profile == L"移动" &&
              IsLayoutRemembered(live, L"Office") && live.layout_profiles[0].snapshot_json == json,
          "The normal model JSON round-trip preserves both profiles, active name and binding");
    if (!restored || live.layout_profiles.size() != 2) return;
    const bool switched = SwitchLayoutProfile(live, L"OFFICE");
    Check(switched && live.active_layout_profile == L"Office" && live.groups.size() == 1 &&
              live.groups[0].x == 192 && live.groups[0].rule.extensions == group.rule.extensions &&
              live.groups[0].manual_order == group.manual_order && live.tiles.size() == 1 &&
              live.tiles[0].x == 360 && live.tiles[0].y == 184,
          "Switching restores the named group, rules, manual order and preferred tile geometry");
    Check(switched && live.items.size() == 3 && live.items[0].loose_pos.x == 24 &&
              live.items[0].pinned_group_id == "documents" && live.items[0].tag_id == L"blue" &&
              live.items[1].path == L"new.txt" && live.items[1].loose_pos.x == 440 && live.items[1].pinned_group_id.empty() &&
              live.items[2].pinned_group_id == model::kAppsTileGroupId,
          "Current files win over old membership, keep new positions and app pins, and discard dangling group pins");
    Check(live.settings.dock_pinned_paths == state.settings.dock_pinned_paths && live.projects == state.projects &&
              !live.quick_access_hotkey && live.todos == state.todos && live.video_wallpaper.source_path == L"current.mp4",
          "Restoring layout leaves Dock, project paths, shortcuts, tasks and video settings untouched");
    Check(SwitchLayoutProfile(live, L"移动") && !live.groups.empty() && live.groups.front().x == 808 &&
              !live.tiles.empty() && live.tiles.front().x == 16, "Switching back uses the second independent snapshot");
    const auto prior = model::SerializeModelStateJson(live);
    for (const auto bad : {"{}", "{", R"({"version":1,"items":[],"groups":[{"id":"x"},{"id":"x"}],"tiles":[]})"}) {
        live.layout_profiles[0].snapshot_json = bad;
        Check(!SwitchLayoutProfile(live, L"Office") && !live.groups.empty() && live.groups[0].x == 808 &&
                  live.active_layout_profile == L"移动", "Invalid layout cannot replace the current desktop");
    }
    live.layout_profiles[0].snapshot_json = prior;
    Check(!SwitchLayoutProfile(live, L"Office") && !RememberLayoutProfile(live, L"Office", true),
          "A nested full desktop configuration is rejected as a profile");
}

void MonitorChanges() {
    model::DesktopModelState state;
    const auto panel = Screen(L"Panel", 0, true);
    const auto left = Screen(L"External", -1920, false);
    state.monitors = {panel};
    LayoutProfileMonitor monitor;
    Check(SaveLayoutProfile(state, L"Mobile") && monitor.Observe(state, 0).empty() &&
              monitor.Observe(state, 5000).empty() && !IsLayoutRemembered(state, L"Mobile"),
          "First use never enables automatic layout switching");
    Check(RememberLayoutProfile(state, L"Mobile", true) && monitor.Observe(state, 6000).empty() &&
              monitor.Observe(state, 7499).empty() && monitor.Observe(state, 7500) == L"Mobile" &&
              monitor.Observe(state, 9000).empty(), "One switch per stable binding, after the hotplug delay");
    state.monitors = {left, panel};
    Check(SaveLayoutProfile(state, L"Desk") && RememberLayoutProfile(state, L"Desk", true) &&
              monitor.Observe(state, 10000).empty(), "A dual-monitor binding coexists with a single-screen one");
    state.monitors = {panel};
    Check(monitor.Observe(state, 11000).empty() && monitor.Observe(state, 14000).empty(),
          "A transient attach and detach does not reapply the original profile");
    state.monitors = {panel, left};
    state.monitors[1].work_area.h -= 40;
    Check(IsLayoutRemembered(state, L"Desk") && monitor.Observe(state, 15000).empty() &&
              monitor.Observe(state, 16500) == L"Desk" && monitor.Observe(state, 18000).empty(),
          "Order and taskbar work-area changes do not disturb a monitor combination");
    state.monitors.clear();
    Check(!RememberLayoutProfile(state, L"Desk", true) && monitor.Observe(state, 20000).empty(),
          "An incomplete monitor query cannot erase or acquire a binding");
    state.monitors = {panel, left};
    Check(IsLayoutRemembered(state, L"Desk") && monitor.Observe(state, 23000).empty(),
          "Recovering from an empty query preserves the settled desktop");
    state.monitors = {panel};
    Check(monitor.Observe(state, 25000).empty() && monitor.Observe(state, 27000) == L"Mobile",
          "Detaching a display restores the remembered single-screen profile");
    Check(RememberLayoutProfile(state, L"Desk", true) && !IsLayoutRemembered(state, L"Mobile") &&
              IsLayoutRemembered(state, L"Desk") && SaveLayoutProfile(state, L"DESK", true) &&
              state.layout_profiles.size() == 2 && IsLayoutRemembered(state, L"Desk"),
          "Rebinding is exclusive and explicit replacement preserves the binding");
    Check(RememberLayoutProfile(state, L"Desk", false) && !IsLayoutRemembered(state, L"Desk") &&
              DeleteLayoutProfile(state, L"Desk") && state.active_layout_profile.empty() &&
              !DeleteLayoutProfile(state, L"Desk") && !SwitchLayoutProfile(state, L"Desk"),
          "Unbind and deletion leave no stale active selection");
}

void Limits() {
    model::DesktopModelState state;
    Check(!SaveLayoutProfile(state, L"  \u3000") && !SaveLayoutProfile(state, std::wstring(41, L'x')) &&
              !SaveLayoutProfile(state, L"bad\nname") && SaveLayoutProfile(state, std::wstring(40, L'许')),
          "Only non-empty, single-line names of up to 40 characters are accepted");
    bool ok = true;
    for (int i = 1; i < 12; ++i) ok = SaveLayoutProfile(state, std::to_wstring(i)) && ok;
    Check(ok && state.layout_profiles.size() == 12 && !SaveLayoutProfile(state, L"extra") &&
              SaveLayoutProfile(state, L"1", true) && state.layout_profiles.size() == 12,
          "Twelve named layouts are allowed, including replacement at capacity");
}

} // namespace

int main() {
    SaveAndRestore();
    MonitorChanges();
    Limits();
    return failures ? 1 : 0;
}
