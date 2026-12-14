#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace pulse {
struct AppState;

namespace app {
// Navigation is per window. Only stable resource IDs and numeric preference
// values are saved, never queries, paths or localized display strings.
struct SettingsPlace {
    int page = -1;
    int scene = -1;
    std::wstring query;
    int selected = 0;
    float scroll = 0;
};

struct SettingsDiscoveryState {
    int scene = -1;
    bool editing = false;
    bool navigating = false;
    float pre_search_scroll = 0;
    float pre_edit_scroll = 0;
    std::vector<int> draft;
    std::vector<SettingsPlace> back;
    std::vector<SettingsPlace> forward;
    std::vector<std::pair<int, int>> undo_defaults;
};

// Share SettingsController's drag capture with menu and title-button rows.
// The suffix is a resource ID, so a stale gesture cannot move another row.
inline constexpr int kPinnedSettingDragBase = 20000;
void BeginPinnedSettingDrag(AppState&, int id, float y, float grab);
void EndPinnedSettingDrag(AppState&, bool drop, float x = 0, float y = 0);
bool IsDiscoveryPinned(const AppState&, int id);
void SelectSettingsPlace(AppState&, int page);
void ResetSettingsPlace(AppState&);
bool TravelSettings(AppState&, bool forward);
void ObserveSettingsChanges(AppState&, const std::vector<std::pair<int, int>>&);
std::vector<std::pair<int, int>> SettingsSnapshot(AppState&);
} // namespace app
} // namespace pulse
