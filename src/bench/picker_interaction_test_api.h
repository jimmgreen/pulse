#pragma once
#include <windows.h>
#include <string>
#include <vector>
namespace pulse::ui {
inline constexpr UINT kPickerInteractionTestMessage = WM_APP + 93;
struct PickerInteractionTest {
    int rendered_glass_mode = -1, rendered_glass_rate = 0;
    bool native_glass_wash_clear = false;
    bool initial_glass_light_ink = false;
    bool saw_light_glass = false;
    unsigned glass_luma_repaints = 0;
    UINT key = 0;
    int command = 0;
    size_t filter_index = 0;
    std::wstring filter_label;
    int edit_id = 0;
    bool ctrl = false, shift = false;
    bool folder = false;
    bool ready = false, visible = false, listing_ready = false;
    bool directory_ready = false;  // Includes an empty, successfully loaded directory.
    int mode = 0;
    float dip = 0;
    POINT item{}, screen_item{}, blank{};
    bool blank_ready = false;
    std::wstring current;
    std::vector<std::wstring> selected_paths;
    bool selected_visible = false;
    HWND rename_edit = nullptr;
    RECT card{}, footer{}, cancel{}, primary{};
    std::wstring cancel_text;
    // Item check boxes (file_picker_dialog_test --checkboxes). Command 41
    // toggles the details-tree folder `tree_toggle`; command 42 clicks `item`
    // with `ctrl`/`shift` held; command 43 moves the pointer to `item`. With
    // `inspect_checks`, per entry: path, folder, tree depth (-1: placeholder
    // row), the centre of the box the production hit test finds on that row,
    // the entry it toggles (-1: no box), and the row body point.
    std::wstring tree_toggle;
    bool inspect_checks = false, tree_ready = false;
    std::vector<std::wstring> row_paths;
    std::vector<int> row_depths, row_check_owners;
    std::vector<bool> row_folders;
    std::vector<POINT> row_checks, row_bodies;
    POINT header_check{-1, -1};
    int checkable_count = -1, checked_count = -1;
    int hover_row = -1, hover_pane = -1, hover_region = 0;
    int selected_tag_count = 0;
    float check_gutter_dip = 0.0f;
    std::wstring chosen, primary_text;
};
}
