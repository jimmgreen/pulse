#pragma once
#include <windows.h>
#include <cstdint>

namespace pulse::picker_places { struct Snapshot; }
namespace pulse::ui {
inline constexpr UINT kPickerJumpUiTestMessage = WM_APP + 96;
struct PickerJumpUiTest {
    UINT size = sizeof(PickerJumpUiTest);
    UINT version = 1;
    bool ready = false;
    const wchar_t* tree_toggle_path = nullptr;
    const wchar_t* tree_select_path = nullptr;
    bool tree_select_add = false, tree_ready = false;
    unsigned tree_row_count = 0;
    wchar_t tree_paths[64][1024]{};
    uint16_t tree_depths[64]{};
    uint8_t tree_kinds[64]{};
    bool tree_expanded[64]{};
    POINT tree_chevrons[64]{}, tree_row_points[64]{};
    RECT tree_filter_buttons[8]{};
    wchar_t tree_save_folder[128]{}, tree_save_series[512]{};
    bool tree_save_clash = false;
    RECT options[4]{};
    unsigned option_count = 0;
    RECT more{};
    POINT row_checks[2]{};
    unsigned row_check_count = 0;
    RECT remove_selection[2]{};
    unsigned remove_count = 0;
    int last_down_hit = -1, last_up_hit = -1, last_activate = -1, current_pressed = -1;
    HWND save_followup_endpoint = nullptr;
    bool save_followup_available = false, save_notify = false, save_copy = false;
    RECT save_notify_option{}, save_copy_option{};
    bool archive_enabled = false;
    bool archive_rows[32]{};
    const wchar_t* archive_worker = nullptr;
    const wchar_t* archive_staging = nullptr;
    const wchar_t* jump_path = nullptr;
    bool jump_file = false;
    RECT context_filters[2]{};
    unsigned context_filter_count = 0;
    // Shown sidebar sections top to bottom, and a point on each title (client px; x < 0: none).
    unsigned sidebar_group_count = 0;
    int sidebar_group_ids[16]{};
    POINT sidebar_headers[16]{};
    int group_drag_state = 0;  // a section title drag: 0 none, 1 pressed, 2 dragging
    RECT new_folder{};
    RECT overwrite_replace{}, overwrite_rename{};
    bool primary_enabled = false;
    RECT footer_tool{};
    const wchar_t* middle_fixture_folder = nullptr;
    unsigned middle_launch_count = 0;
    bool middle_file = false;
    wchar_t middle_path[1024]{};
    RECT middle_open_folder{};
    RECT open_folder_menu{};
    RECT filename{}, format_more{};
    RECT formats[64]{};
    int format_indices[64]{};
    unsigned format_count = 0;
    bool set_pulse_fixture = false;
    const wchar_t* pulse_paths[8]{};
    bool pulse_directories[8]{};
    unsigned pulse_count = 0;
    bool pulse_sizes_present = false;
    uint64_t pulse_sizes[8]{};
    RECT pulse_use{}, pulse_more{}, pulse_items[8]{};
    unsigned basket_count = 0;
    bool live_conflict = false, save_invalid = false, save_draft_checked = false;
    RECT live_rename{}, live_save{}, suggestions_more{}, suggestions[4]{};
    unsigned suggestion_count = 0;
    int suggestion_kinds[4]{};
    wchar_t save_warning[1024]{};
    wchar_t save_space[128]{}, save_conflict_text[1024]{};
    RECT save_summary{}, save_space_rect{}, save_conflict_rect{};
    bool set_save_probe_fixture = false, save_probe_space_known = false;
    DWORD save_probe_attributes = INVALID_FILE_ATTRIBUTES;
    uint64_t save_probe_free_bytes = 0;
    wchar_t save_format_notice[1024]{};
    unsigned series_badge_count = 0;
    uint64_t validation_generation = 0;
    const picker_places::Snapshot* tray_snapshot = nullptr;
    bool tray_remove_after_open = false;
    wchar_t tray_consume_token[256]{};
    RECT tray_remove_option{};
    bool saving_to_tray = false;
    wchar_t save_to_tray_token[256]{};
    RECT save_filter_all{}, save_filter_same{};
    bool set_tray_fixture = false, tray_present = false;
    unsigned tray_count = 0;
    uint64_t tray_revision = 1, tray_total = 0;
    const wchar_t* tray_paths[128]{};
    unsigned tray_flags[128]{}; // 1 missing, 2 inflight, 4 directory
    wchar_t tray_tokens[8][256]{};
    wchar_t tray_more_token[256]{}, tray_all_token[256]{};
    wchar_t tray_previous_token[256]{}, tray_next_token[256]{};
    unsigned tray_page = 0;
    uint64_t tray_sizes[128]{};
    float client_width_dip = 0;
    bool preview_requested = false;
    float preview_width_dip = 0;
    RECT preview_bounds{};
    unsigned selected_count = 0;
    RECT preview_copy{}, preview_reveal{}, time_filter{}, only_new_filter{}, compact_filters{};
    uint64_t set_new_since = 0;
    bool only_new = false;
    int active_time_filter = 0;
    unsigned new_badge_count = 0;
    const wchar_t* display_prefs_json = nullptr;
    const wchar_t* tag_mapping = nullptr;
    bool inspect_group_headers = false;
    int group_by = 0;
    unsigned group_count = 0;
    wchar_t group_labels[8][128]{};
    uint32_t group_colors[8]{};
    int group_counts[8]{};
    bool group_collapsed[8]{};
    POINT group_header_points[8]{};
    int display_command = 0;
    bool show_hidden = false, show_protected = false, show_extensions = true;
    int sort_column = 0, folder_mode = 0;
    bool sort_descending = false;
    unsigned display_count = 0, muted_count = 0;
    bool muted_rows[32]{};
    wchar_t validation_notice[1024]{};
    bool strict_type_rejected = false;
    wchar_t raw_names[32][260]{}, drawn_names[32][260]{};
    bool dimensions_column = false;
    wchar_t dimensions[32][64]{};
    wchar_t format_note[1024]{}, format_static_text[1024]{}, format_tooltip[2048]{};
    RECT format_note_rect{};
    bool inspect_hover = false;
    POINT inspect_hover_point{};
    RECT view_menu{};
    RECT selection_clear{}, selection_more{};
    unsigned footer_selection_count = 0;
    bool selection_clear_focused = false;
    wchar_t selection_sources[8][260]{};
    bool selection_tray[8]{};
    wchar_t selection_summary[512]{};
    // Unified 搜索或跳转. set_jump_fixture: pinyin on, no Pulse/program places, and an
    // index stub that answers jump_fixture_query with jump_fixture_result only.
    bool set_jump_fixture = false;
    const wchar_t* jump_fixture_query = nullptr;
    const wchar_t* jump_fixture_result = nullptr;
    // inspect_jump: the open panel. kinds: 0 best 1 name 2 pinyin/initials 3 path
    // 4 this folder 5 index 6 create 7 open 8 recent 9 favorite.
    bool inspect_jump = false, jump_open = false, address_editing = false, address_focused = false;
    int jump_selected = -1;
    unsigned jump_row_count = 0;
    int jump_kinds[32]{};
    wchar_t jump_paths[32][1024]{}, jump_notes[32][128]{};
    wchar_t address_text[1024]{}, list_search[256]{}, search_box_text[256]{};
    unsigned list_count = 0;
    wchar_t list_names[32][260]{};
    bool live_replace = false;
};
}
