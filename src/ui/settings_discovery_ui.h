#pragma once
#include "settings_page_ids.h"
#include <string>
#include <vector>

namespace pulse::ui {

enum class HubMode { None, Home, Scenes, Scene, Edit, Recent, Changed, Results };
enum class HubAction {
    None, Back, Forward, Customize, Scenes, Scene, Recent, Reveal, Control, Pin,
    Reset, Restore, Drag, Cancel, Done, Suggested, ResetAll, UndoAll,
    Clear, Find, LightDark
};

// Keep a stable identity across press/release even when a sort or a pref change
// moves an item to another row. String table IDs are unsigned 16-bit values.
constexpr int HubKey(HubAction action, int id = 0) {
    return static_cast<int>(action) * 65536 + id;
}
constexpr HubAction HubOperation(int key) { return static_cast<HubAction>(key / 65536); }
constexpr int HubId(int key) { return key & 65535; }

struct SettingTile {
    int id = 0;
    std::wstring label, detail, category, value, before, timestamp;
    bool writable = false;
    bool toggle = false;
    bool checked = false;
    bool pinned = false;
    bool modified = false;
    bool can_restore = false;
    int prerequisite = 0;
};
struct SettingsHubView {
    HubMode mode = HubMode::None;
    int scene = -1;
    int changed = 0;
    int pinned_count = 0;
    int drag_held = -1;
    float drag_top = 0;
    bool undo_defaults = false;
    std::wstring back_label;
    bool forward = false;
    std::vector<SettingTile> items;
};

} // namespace pulse::ui
