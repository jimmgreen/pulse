#include "../ui/window_effect_support.h"
#include "../common/app_runtime_paths.h"
// app_prefs.cpp — Persist general settings; sync 开机自启 with the Run key.
#include "app_prefs.h"
#include "browser_column_prefs.h"
#include "ui_layout.h"
#include "status_items.h"
#include "blank_pane_click.h"
#include "startup_launch.h"
#include "default_file_manager.h"
#include "shell_integration_registry.h"
#include "session.h"
#include "toolbar_tools.h"
#include "../ui/panel_metrics.h"
#include "../ui/mtime_hint.h"
#include "../ui/theme_look.h"
#include "../common/json_utils.h"
#include "window_glass_prefs.h"
#include "../common/config_json.h"
#include "../common/utf8_file.h"
#include "../common/async_file_writer.h"
#include "../common/runtime_log.h"
#include <windows.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cwctype>
#include <utility>

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shell32.lib")

namespace pulse::app {
namespace {

constexpr const wchar_t* kRunKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunValue = L"Pulse";

std::wstring ExePath() {
    return app_runtime_paths::StableEntryPath();
}

} // namespace

namespace {

bool IsStoredWallpaper(const std::wstring& path, const std::wstring& dir) {
    const std::wstring prefix = dir + L"\\";
    if (!path.starts_with(prefix)) return false;
    const std::wstring name = path.substr(prefix.size());
    return name.find_first_of(L"\\/") == std::wstring::npos &&
        (name.starts_with(L"wallpaper.") ||
         (name.starts_with(L"pwp") && name.find(L".tmp.") != std::wstring::npos));
}

} // namespace

void AppPrefs::ResetToDefaults() {
    launch_on_startup = false;
    keep_running_on_close = false;
    notify_icon_mode = 0;
    open_folders_in_pulse = false;
    take_over_win_e = false;
    take_over_this_pc = false;
    take_over_recycle_bin = false;
    integration_enabled = false;
    integration_folders = integration_win_e = integration_this_pc = integration_recycle_bin = true;
    integration_configured = false;
    integration_residual = false;
    integration_incomplete = false;
    take_over_explorer_windows = false;
    shell_tag_menu = false;
    verify_copies = false;
    show_status_performance = false;
    show_pinned_tab_names = true;
    list_smart_date = true;
    list_zebra_rows = true;
    list_tree_sticky = true;
    list_scroll_past_end = true;
    list_size_bar = false;
    folder_size_auto = true;
    photo_wall_auto = false;
    photo_wall_hint = true;
    list_selection_outline = false;
    list_thumbnail_badges = true;
    folder_card_style = false;
    folder_card_preset = 0;
    folder_card_photos = true;
    folder_card_tags = true;
    folder_card_fan = true;
    folder_card_glass = 55;
    media_columns = true;
    media_views = {};
    list_mtime_hint = 1;
    list_mtime_range = 7;
    list_mtime_palette = 0;
    list_mtime_fade = list_mtime_tree = list_mtime_other_views = list_mtime_bold = list_mtime_flash = true;
    list_icon_folder_size = true;
    sync_onedrive = sync_svn = git_plain_terms = true;
    single_click_open = hover_select = item_checkboxes = false;
    double_click_interval_ms = 0;
    name_highlight = 0;
    folder_sort_mode = 0;
    details_columns = ui::kDetailsColumnsDefault;
    details_column_order = ui::kDetailsColumnOrderDefault;
    startup_open = 0;
    new_tab_open = 0;
    open_pulse_icon = open_this_pc = open_win_e = arrange_gap = 0;
    new_window_shows = 2;
    arrange_include_minimized = false;
    external_open = 0;
    close_window_with_last_tab = true;
    close_tab_on_double_click = false;
    sidebar_new_tab = false;
    dim_inactive_panes = true;
    context_menu_icon_style = 0;
    confirm_recycle_delete = false;
    start_in_tray = false;
    lan_discovery = true;
    network_recent_enabled = true;
    recent_items_enabled = true;
    show_hidden_shares = false;
    lan_cache_mode = 0;
    home_folder.clear();
    text_render = 0;
    ui_font_scale = 100;
    folder_views.Clear();
    folder_sorts.Clear();
    folder_groups.Clear();
    search_pinyin = true;
    search_enabled = true;
    global_search_enabled = false;
    global_search_modifiers = 1;
    global_search_key = 32;
    global_search_width = 0;
    global_search_height = 0;
    global_search_positioned = false;
    global_search_x = global_search_y = 0;
    global_search_double_ctrl = true;
    global_search_double_ctrl_ms = 300;
    dialog_jump_bar = true;
    dialog_jump_auto = false;
    dialog_adaptive_legacy = true;
    jump_history = true;
    global_search_apps = true;
    global_search_apps_first = false;
    global_search_sort = 0;
    global_search_sort_desc = false;
    global_search_folders = 0;
    global_search_group = 0;
    show_hidden_files = false;
    show_file_extensions = true;
    show_protected_os_files = false;
    blank_click_action = kBlankClickOff;
    preview_trigger = kPreviewTriggerHover;
    hover_preview_delay_ms = 500;
    hover_card_size = kHoverCardMedium;
    preview_size = kPreviewSizeFit;
    preview_remember_size = true;
    preview_rect_x = preview_rect_y = preview_rect_w = preview_rect_h = 0;
    preview_space_closes = true;
    global_quick_look_space = true;
    preview_loop = kPreviewLoopAnimations;
    hold_preview_ms = 0;
    preview_key_hint_left = 3;
    preview_prefer_system = false;
    preview_volume_percent = 100;
    preview_muted = false;
    preview_immersive = true;
    preview_filmstrip_collapsed = false;
    change_tracking_enabled = false;
    change_tracking_days = 7;
    theme_mode = -1;
    ui_mode = L"pro";
    ui_sidebar_mode = 0;
    ui_sidebar_side = 0;
    ui_sidebar_full = false;
    ui_panel_cards = false;
    ui_address_title = false;
    ui_details_dock = 0;
    details_bottom_height = 240;
    ui_extension_dock = 0;
    ui_sidebar_lite = false;
    ui_show_tabs = true;
    ui_address_in_title = false;
    ui_command_mode = 0;
    ui_command_dock = 0;
    ui_toolbar_labels = true;
    ui_show_title_brand = true;
    ui_status_bar = true;
    ui_selection_float = false;
    ui_radius = 0;
    ui_title_buttons = L"win,layout,settings,|,theme,-ai";
    ui_status_items = std::wstring(kStatusItemsDefault);
    ui_theme.clear();
    ui_icon_theme.clear();
    ui_command_icons.clear();
    ui_layout_source.clear();
    ui_saved_layouts.clear();
    ui_theme_accent.clear();
    ui_contrast = -1;
    ui_selection_style = -1;
    ui_tab_style = -1;
    ui_icon_two_tone = -1;
    ui_icon_stroke = -1;
    language = L"system";
    window_glass = {};
    window_effect = L"mica-alt";
    menu_acrylic = true;
    background_image.clear();
    wallpaper_look = 50;
    wallpaper_blur = 14;
    frame_transparency = 10;
    row_height = 34;
    sidebar_width = 224;
    ui_search_width = 0;
    ui_spacing = ui::kUiSpacingDefault;
    ui_bar_height = ui::kUiBarHeightDefault;
    address_search_current = false;
    address_search_content = false;
    content_scope = 0;
    tray_icon_size = 48;
    shelf_shake_enabled = true;
    shelf_shake_sensitivity = 1;
    shelf_summon_pos = 0;
    shelf_auto_hide = true;
    shelf_has_last_pos = false;
    shelf_last_x = shelf_last_y = 0;
    shelf_pinned = false;
    shelf_view_grid = true;
    show_hints = true;
    status_hints_learned = false;
    auto_check_updates = true;
    tips_seen = 0;
    toolbar_new_primary = 0;
    toolbar_last_new = 0;
    toolbar_tools = app::DefaultToolbarTools();
    toolbar_view_left_tools.clear();
    toolbar_view_right_tools.clear();
    toolbar_suggested.clear();
    toolbar_view_order = app::NormalizeToolbarViewOrder({});
    toolbar_selection = app::DefaultToolbarSelection();
    selection_chip_cap = app::kSelectionChipCapDefault;
    toolbar_apps.clear();
    toolbar_app_breaks.clear();
    accent_rgb.clear();
    accent_follow_system = false;
    custom_tag_colors.clear();
    recent_tags.clear();
    settings_discovery.clear();
    extension_publish_trusted.clear();
    extension_columns_hidden.clear();
    extension_column_widths.clear();
    picker_folders.clear();
    shortcuts.clear();
    duplicate_scan_scope = 0;
    duplicate_scan_folder.clear();
    duplicate_scan_drive.clear();
}

std::wstring AppPrefs::ToJson() const {
    std::wstring escaped_effect;
    std::wstring escaped_image;
    std::wstring escaped_language;
    std::wstring escaped_home;
    pulse::json::Escape(window_effect, escaped_effect);
    pulse::json::Escape(home_folder, escaped_home);
    pulse::json::Escape(background_image, escaped_image);
    pulse::json::Escape(language, escaped_language);
    std::wstring out = L"{\n  \"version\":4,\n  \"launch_on_startup\":";
    out += launch_on_startup ? L"true" : L"false";
    out += L",\n  \"keep_running_on_close\":";
    out += keep_running_on_close ? L"true" : L"false";
    out += L",\n  \"notify_icon_mode\":";
    out += std::to_wstring(notify_icon_mode >= 0 && notify_icon_mode <= 2 ? notify_icon_mode : 0);
    out += L",\n  \"open_folders_in_pulse\":";
    out += open_folders_in_pulse ? L"true" : L"false";
    out += L",\n  \"integration_enabled\":";
    out += integration_enabled ? L"true" : L"false";
    out += L",\n  \"integration_folders\":";
    out += integration_folders ? L"true" : L"false";
    out += L",\n  \"integration_win_e\":";
    out += integration_win_e ? L"true" : L"false";
    out += L",\n  \"integration_this_pc\":";
    out += integration_this_pc ? L"true" : L"false";
    out += L",\n  \"integration_recycle_bin\":";
    out += integration_recycle_bin ? L"true" : L"false";
    out += L",\n  \"take_over_explorer_windows\":";
    out += take_over_explorer_windows ? L"true" : L"false";
    out += L",\n  \"shell_tag_menu\":";
    out += shell_tag_menu ? L"true" : L"false";
    out += L",\n  \"verify_copies\":";
    out += verify_copies ? L"true" : L"false";
    out += L",\n  \"show_status_performance\":";
    out += show_status_performance ? L"true" : L"false";
    out += L",\n  \"show_pinned_tab_names\":";
    out += show_pinned_tab_names ? L"true" : L"false";
    out += L",\n  \"list_smart_date\":";
    out += list_smart_date ? L"true" : L"false";
    out += L",\n  \"list_zebra_rows\":";
    out += list_zebra_rows ? L"true" : L"false";
    out += L",\n  \"list_tree_sticky\":";
    out += list_tree_sticky ? L"true" : L"false";
    out += L",\n  \"list_scroll_past_end\":";
    out += list_scroll_past_end ? L"true" : L"false";
    out += L",\n  \"list_size_bar\":";
    out += list_size_bar ? L"true" : L"false";
    out += L",\n  \"folder_size_auto\":";
    out += folder_size_auto ? L"true" : L"false";
    out += L",\n  \"photo_wall_hint\":";
    out += photo_wall_hint ? L"true" : L"false";
    out += L",\n  \"photo_wall_auto\":";
    out += photo_wall_auto ? L"true" : L"false";
    out += L",\n  \"list_tag_name_color\":";
    out += list_tag_name_color ? L"true" : L"false";
    out += L",\n  \"list_selection_outline\":";
    out += list_selection_outline ? L"true" : L"false";
    out += L",\n  \"list_thumbnail_badges\":";
    out += list_thumbnail_badges ? L"true" : L"false";
    out += L",\n  \"folder_card_style\":";
    out += folder_card_style ? L"true" : L"false";
    out += L",\n  \"folder_card_preset\":";
    out += std::to_wstring(folder_card_preset >= 0 && folder_card_preset <= 7 ? folder_card_preset : 0);
    out += L",\n  \"folder_card_photos\":";
    out += folder_card_photos ? L"true" : L"false";
    out += L",\n  \"folder_card_tags\":";
    out += folder_card_tags ? L"true" : L"false";
    out += L",\n  \"folder_card_fan\":";
    out += folder_card_fan ? L"true" : L"false";
    out += L",\n  \"folder_card_glass\":";
    out += std::to_wstring(folder_card_glass >= 0 && folder_card_glass <= 100 ? folder_card_glass : 55);
    out += L",\n  \"media_columns\":";
    out += media_columns ? L"true" : L"false";
    for (size_t i = 0; i < media_views.profiles.size(); ++i) {
        out += L",\n  \"media_fields_" + std::to_wstring(i + 1) + L"\":";
        out += std::to_wstring(media_views.Get({}, static_cast<int>(i) + 1).fields & ui::kAllowedMediaMasks[i]);
    }
    out += L",\n  \"media_views\":[";
    bool first_view = true;
    for (const auto& record : media_views.Records()) {
        std::wstring escaped;
        pulse::json::Escape(record, escaped);
        if (!first_view) out += L",";
        out += L"\"" + escaped + L"\"";
        first_view = false;
    }
    out += L"]";
    out += L",\n  \"list_mtime_hint\":" + std::to_wstring(list_mtime_hint);
    out += L",\n  \"list_mtime_range\":" + std::to_wstring(list_mtime_range);
    out += L",\n  \"list_mtime_palette\":" + std::to_wstring(list_mtime_palette);
    out += L",\n  \"name_highlight\":" + std::to_wstring(name_highlight);
    const std::pair<const wchar_t*, bool> mtime_flags[] = {
        {L"list_mtime_fade", list_mtime_fade}, {L"list_mtime_tree", list_mtime_tree},
        {L"list_mtime_other_views", list_mtime_other_views}, {L"list_mtime_bold", list_mtime_bold},
        {L"list_mtime_flash", list_mtime_flash}, {L"sync_onedrive", sync_onedrive}, {L"sync_svn", sync_svn},
        {L"git_plain_terms", git_plain_terms}, {L"list_icon_folder_size", list_icon_folder_size},
        {L"single_click_open", single_click_open}, {L"hover_select", hover_select},
        {L"item_checkboxes", item_checkboxes}};
    for (const auto& [name, on] : mtime_flags) {
        out += L",\n  \"";
        out += name;
        out += L"\":";
        out += on ? L"true" : L"false";
    }
    out += L",\n  \"vertical_tabs\":";
    out += vertical_tabs ? L"true" : L"false";
    out += L",\n  \"tab_active_style\":" + std::to_wstring(tab_active_style);
    out += L",\n  \"tab_layout\":" + std::to_wstring(tab_layout);
    out += L",\n  \"tab_max_rows\":" + std::to_wstring(tab_max_rows);
    out += L",\n  \"tab_overflow_list\":" + std::wstring(tab_overflow_list ? L"true" : L"false");
    out += L",\n  \"favorites_bar\":";
    out += favorites_bar ? L"true" : L"false";
    out += L",\n  \"favorites_bar_icon_only\":";
    out += favorites_bar_icon_only ? L"true" : L"false";
    out += L",\n  \"tray_hide_when_empty\":";
    out += tray_hide_when_empty ? L"true" : L"false";
    out += L",\n  \"shelf_shake_enabled\":";
    out += shelf_shake_enabled ? L"true" : L"false";
    out += L",\n  \"shelf_shake_sensitivity\":" + std::to_wstring(std::clamp(shelf_shake_sensitivity, 0, 2));
    out += L",\n  \"shelf_summon_pos\":" + std::to_wstring(std::clamp(shelf_summon_pos, 0, 2));
    out += L",\n  \"shelf_auto_hide\":";
    out += shelf_auto_hide ? L"true" : L"false";
    out += L",\n  \"shelf_has_last_pos\":";
    out += shelf_has_last_pos ? L"true" : L"false";
    out += L",\n  \"shelf_last_x\":" + std::to_wstring(shelf_last_x);
    out += L",\n  \"shelf_last_y\":" + std::to_wstring(shelf_last_y);
    out += L",\n  \"shelf_pinned\":";
    out += shelf_pinned ? L"true" : L"false";
    out += L",\n  \"shelf_view_grid\":";
    out += shelf_view_grid ? L"true" : L"false";
    out += L",\n  \"sidebar_collapsed\":";
    out += sidebar_collapsed ? L"true" : L"false";
    out += L",\n  \"folder_sort_mode\":";
    out += std::to_wstring(folder_sort_mode >= 0 && folder_sort_mode <= 2 ? folder_sort_mode : 0);
    out += L",\n  \"details_columns\":";
    out += std::to_wstring(ui::NormalizeDetailsColumns(details_columns));
    out += L",\n  \"details_columns_v\":2";
    out += L",\n  \"details_column_order\":\"";
    out += ui::FormatDetailsColumnOrder(details_column_order);
    out += L"\"";
    out += L",\n  \"startup_open\":";
    out += startup_open == 1 ? L"1" : L"0";
    out += L",\n  \"new_tab_open\":";
    out += new_tab_open == 1 ? L"1" : L"0";
    out += L",\n  \"external_open\":";
    out += std::to_wstring(external_open >= 0 && external_open <= 2 ? external_open : 0);
    out += L",\n  \"open_pulse_icon\":" + std::to_wstring(open_pulse_icon >= 0 && open_pulse_icon <= 2 ? open_pulse_icon : 0);
    out += L",\n  \"open_this_pc\":" + std::to_wstring(open_this_pc >= 0 && open_this_pc <= 1 ? open_this_pc : 0);
    out += L",\n  \"open_win_e\":" + std::to_wstring(open_win_e >= 0 && open_win_e <= 2 ? open_win_e : 0);
    out += L",\n  \"new_window_shows\":" + std::to_wstring(new_window_shows >= 0 && new_window_shows <= 2 ? new_window_shows : 2);
    out += L",\n  \"arrange_gap\":" + std::to_wstring(arrange_gap >= 0 && arrange_gap <= 1 ? arrange_gap : 0);
    out += L",\n  \"arrange_include_minimized\":";
    out += arrange_include_minimized ? L"true" : L"false";
    out += L",\n  \"close_window_with_last_tab\":";
    out += close_window_with_last_tab ? L"true" : L"false";
    out += L",\n  \"close_tab_on_double_click\":";
    out += close_tab_on_double_click ? L"true" : L"false";
    out += L",\n  \"sidebar_new_tab\":";
    out += sidebar_new_tab ? L"true" : L"false";
    out += L",\n  \"dim_inactive_panes\":";
    out += dim_inactive_panes ? L"true" : L"false";
    out += L",\n  \"context_menu_icon_style\":";
    out += std::to_wstring(context_menu_icon_style);
    out += L",\n  \"confirm_recycle_delete\":";
    out += confirm_recycle_delete ? L"true" : L"false";
    out += L",\n  \"start_in_tray\":";
    out += start_in_tray ? L"true" : L"false";
    out += L",\n  \"lan_discovery\":";
    out += lan_discovery ? L"true" : L"false";
    out += L",\n  \"network_recent_enabled\":";
    out += network_recent_enabled ? L"true" : L"false";
    out += L",\n  \"recent_items_enabled\":";
    out += recent_items_enabled ? L"true" : L"false";
    out += L",\n  \"show_hidden_shares\":";
    out += show_hidden_shares ? L"true" : L"false";
    out += L",\n  \"lan_cache_mode\":";
    out += std::to_wstring(lan_cache_mode);
    out += L",\n  \"home_folder\":\"";
    out += escaped_home;
    out += L"\"";
    out += L",\n  \"text_render\":";
    out += std::to_wstring(text_render >= 0 && text_render <= 2 ? text_render : 0);
    out += L",\n  \"ui_font_scale\":";
    out += std::to_wstring(NormalizeUiFontScale(ui_font_scale));
    out += L",\n  \"show_hidden_files\":";
    out += show_hidden_files ? L"true" : L"false";
    out += L",\n  \"show_file_extensions\":";
    out += show_file_extensions ? L"true" : L"false";
    out += L",\n  \"show_protected_os_files\":";
    out += show_protected_os_files ? L"true" : L"false";
    out += L",\n  \"search_pinyin\":";
    out += search_pinyin ? L"true" : L"false";
    out += L",\n  \"search_enabled\":";
    out += search_enabled ? L"true" : L"false";
    out += L",\n  \"global_search_enabled\":";
    out += global_search_enabled ? L"true" : L"false";
    out += L",\n  \"global_search_modifiers\":" + std::to_wstring(global_search_modifiers);
    out += L",\n  \"global_search_key\":" + std::to_wstring(global_search_key);
    out += L",\n  \"global_search_width\":" + std::to_wstring(global_search_width);
    out += L",\n  \"global_search_height\":" + std::to_wstring(global_search_height);
    out += L",\n  \"global_search_positioned\":";
    out += global_search_positioned ? L"true" : L"false";
    out += L",\n  \"global_search_x\":" + std::to_wstring(global_search_x);
    out += L",\n  \"global_search_y\":" + std::to_wstring(global_search_y);
    out += L",\n  \"global_search_double_ctrl\":";
    out += global_search_double_ctrl ? L"true" : L"false";
    out += L",\n  \"global_search_double_ctrl_ms\":" + std::to_wstring(global_search_double_ctrl_ms);
    out += L",\n  \"dialog_jump_bar\":";
    out += dialog_jump_bar ? L"true" : L"false";
    out += L",\n  \"dialog_jump_auto\":";
    out += dialog_jump_auto ? L"true" : L"false";
    out += L",\n  \"dialog_adaptive_legacy\":";
    out += dialog_adaptive_legacy ? L"true" : L"false";
    out += L",\n  \"jump_history\":";
    out += jump_history ? L"true" : L"false";
    out += L",\n  \"global_search_apps\":";
    out += global_search_apps ? L"true" : L"false";
    out += L",\n  \"global_search_apps_first\":";
    out += global_search_apps_first ? L"true" : L"false";
    out += L",\n  \"global_search_sort\":" + std::to_wstring(global_search_sort);
    out += L",\n  \"global_search_sort_desc\":";
    out += global_search_sort_desc ? L"true" : L"false";
    out += L",\n  \"global_search_folders\":" + std::to_wstring(global_search_folders);
    out += L",\n  \"global_search_group\":" + std::to_wstring(global_search_group);
    out += L",\n  \"double_click_interval_ms\":" + std::to_wstring(NormalizeDoubleClickInterval(double_click_interval_ms));
    out += L",\n  \"blank_click_action\":";
    out += std::to_wstring(blank_click_action);
    // Kept for older builds, which only know on/off.
    out += L",\n  \"blank_click_go_back\":";
    out += blank_click_action != kBlankClickOff ? L"true" : L"false";
    out += L",\n  \"preview_trigger\":" + std::to_wstring(NormalizePreviewTrigger(preview_trigger));
    out += L",\n  \"hover_preview_delay_ms\":" + std::to_wstring(NormalizeHoverPreviewDelay(hover_preview_delay_ms));
    out += L",\n  \"hover_card_size\":" + std::to_wstring(NormalizeHoverCardSize(hover_card_size));
    out += L",\n  \"preview_size\":" + std::to_wstring(NormalizePreviewSize(preview_size));
    out += L",\n  \"preview_remember_size\":";
    out += preview_remember_size ? L"true" : L"false";
    out += L",\n  \"preview_rect_x\":" + std::to_wstring(preview_rect_x);
    out += L",\n  \"preview_rect_y\":" + std::to_wstring(preview_rect_y);
    out += L",\n  \"preview_rect_w\":" + std::to_wstring((std::max)(0, preview_rect_w));
    out += L",\n  \"preview_rect_h\":" + std::to_wstring((std::max)(0, preview_rect_h));
    out += L",\n  \"preview_space_closes\":";
    out += preview_space_closes ? L"true" : L"false";
    out += L",\n  \"global_quick_look_space\":";
    out += global_quick_look_space ? L"true" : L"false";
    out += L",\n  \"preview_loop\":" + std::to_wstring(NormalizePreviewLoop(preview_loop));
    out += L",\n  \"hold_preview_ms\":" + std::to_wstring(NormalizeHoldPreview(hold_preview_ms));
    out += L",\n  \"preview_key_hint_left\":" + std::to_wstring(std::clamp(preview_key_hint_left, 0, 3));
    out += L",\n  \"preview_prefer_system\":";
    out += preview_prefer_system ? L"true" : L"false";
    out += L",\n  \"preview_volume_percent\":" + std::to_wstring(std::clamp(preview_volume_percent, 0, 100));
    out += L",\n  \"preview_muted\":";
    out += preview_muted ? L"true" : L"false";
    out += L",\n  \"preview_immersive\":";
    out += preview_immersive ? L"true" : L"false";
    out += L",\n  \"preview_filmstrip_collapsed\":";
    out += preview_filmstrip_collapsed ? L"true" : L"false";
    out += L",\n  \"change_tracking_enabled\":";
    out += change_tracking_enabled ? L"true" : L"false";
    out += L",\n  \"change_tracking_days\":";
    out += std::to_wstring(change_tracking_days == 1 || change_tracking_days == 3 ? change_tracking_days : 7);
    out += L",\n  \"theme_mode\":";
    out += std::to_wstring(theme_mode);
    out += L",\n  \"ui_mode\":\"" + ui_mode + L"\"";  // always one of three plain ids
    out += L",\n  \"ui_sidebar\":" + std::to_wstring(ui_sidebar_mode);
    out += L",\n  \"ui_sidebar_side\":" + std::to_wstring(ui_sidebar_side);
    out += L",\n  \"ui_sidebar_full\":" + std::wstring(ui_sidebar_full ? L"true" : L"false");
    out += L",\n  \"ui_panel_cards\":" + std::wstring(ui_panel_cards ? L"true" : L"false");
    out += L",\n  \"ui_address_title\":" + std::wstring(ui_address_title ? L"true" : L"false");
    out += L",\n  \"ui_details_dock\":" + std::to_wstring(ui_details_dock);
    out += L",\n  \"details_bottom_height\":" + std::to_wstring(details_bottom_height);
    out += L",\n  \"ui_extension_dock\":" + std::to_wstring(ui_extension_dock);
    out += L",\n  \"ui_sidebar_lite\":" + std::wstring(ui_sidebar_lite ? L"true" : L"false");
    out += L",\n  \"ui_tabs\":" + std::wstring(ui_show_tabs ? L"true" : L"false");
    out += L",\n  \"ui_address_in_title\":" + std::wstring(ui_address_in_title ? L"true" : L"false");
    out += L",\n  \"ui_commands\":" + std::to_wstring(ui_command_mode);
    out += L",\n  \"ui_command_dock\":" + std::to_wstring(ui_command_dock);
    out += L",\n  \"ui_toolbar_labels\":" + std::wstring(ui_toolbar_labels ? L"true" : L"false");
    out += L",\n  \"ui_show_title_brand\":" + std::wstring(ui_show_title_brand ? L"true" : L"false");
    out += L",\n  \"ui_status_bar\":" + std::wstring(ui_status_bar ? L"true" : L"false");
    out += L",\n  \"ui_selection_float\":" + std::wstring(ui_selection_float ? L"true" : L"false");
    out += L",\n  \"ui_rounded\":" + std::wstring(ui_radius > 0 ? L"true" : L"false");
    out += L",\n  \"ui_radius\":" + std::to_wstring(ui_radius);
    out += L",\n  \"ui_title_buttons\":\"" + NormalizeTitleButtons(ui_title_buttons) + L"\"";  // ids, commas, '-', '|' only
    out += L",\n  \"ui_status_items\":\"" + NormalizeStatusItems(ui_status_items) + L"\"";  // ids, commas, '-', "ext:" ids only
    {
        std::wstring escaped_theme;
        pulse::json::Escape(ui_theme, escaped_theme);
        out += L",\n  \"ui_theme\":\"" + escaped_theme + L"\"";
        out += L",\n  \"ui_theme_accent\":\"" + (ui_theme_accent.size() == 6 ? ui_theme_accent : std::wstring()) + L"\"";
        std::wstring escaped_icon_theme;
        pulse::json::Escape(ui_icon_theme, escaped_icon_theme);
        out += L",\n  \"ui_icon_theme\":\"" + escaped_icon_theme + L"\"";
        std::wstring escaped_command_icons;
        pulse::json::Escape(ui_command_icons, escaped_command_icons);
        out += L",\n  \"ui_command_icons\":\"" + escaped_command_icons + L"\"";
        out += L",\n  \"ui_contrast\":" + std::to_wstring(std::clamp(ui_contrast, -1, 2));
        out += L",\n  \"ui_selection_style\":" + std::to_wstring(std::clamp(ui_selection_style, -1, 2));
        out += L",\n  \"ui_tab_style\":" + std::to_wstring(std::clamp(ui_tab_style, -1, 2));
        out += L",\n  \"ui_icon_two_tone\":" + std::to_wstring(std::clamp(ui_icon_two_tone, -1, 1));
        out += L",\n  \"ui_icon_stroke\":" +
               std::to_wstring(ui_icon_stroke < 0 ? -1 : pulse::ui::NormalizeLookIconStroke(ui_icon_stroke));
        std::wstring escaped_source;
        pulse::json::Escape(ui_layout_source, escaped_source);
        out += L",\n  \"ui_layout_source\":\"" + escaped_source + L"\"";
        out += L",\n  \"ui_saved_layouts\":[";
        for (size_t i = 0; i < ui_saved_layouts.size(); ++i) {
            std::wstring escaped_layout;
            pulse::json::Escape(ui_saved_layouts[i], escaped_layout);
            out += (i ? L",\"" : L"\"") + escaped_layout + L"\"";
        }
        out += L"]";
    }
    out += L",\n  \"language\":\"";
    out += escaped_language;
    out += L"\"";
    out += L",\n  \"window_effect\":\"";
    out += escaped_effect;
    out += L"\",\n  \"menu_acrylic\":";
    out += menu_acrylic ? L"true" : L"false";
    out += L",\n  \"background_image\":\"";
    out += escaped_image;
    out += L"\",\n  \"row_height\":";
    out += std::to_wstring(row_height);
    out += L",\n  \"sidebar_width\":" + std::to_wstring(sidebar_width);
    out += L",\n  \"ui_search_width\":" + std::to_wstring(ui_search_width);
    out += L",\n  \"ui_spacing\":" + std::to_wstring(ui_spacing);
    out += L",\n  \"ui_bar_height\":" + std::to_wstring(ui_bar_height);
    out += L",\n  \"address_search_current\":" + std::to_wstring(address_search_current);
    out += L",\n  \"address_search_content\":" + std::to_wstring(address_search_content);
    out += L",\n  \"content_scope\":" + std::to_wstring(content_scope);
    out += L",\n  \"tray_icon_size\":";
    out += std::to_wstring(tray_icon_size);
    out += L",\n  \"show_hints\":";
    out += show_hints ? L"true" : L"false";
    out += L",\n  \"status_hints_learned\":";
    out += status_hints_learned ? L"true" : L"false";
    out += L",\n  \"auto_check_updates\":";
    out += auto_check_updates ? L"true" : L"false";
    out += L",\n  \"tips_seen\":" + std::to_wstring(tips_seen);
    out += L",\n  \"toolbar_new_primary\":" + std::to_wstring(toolbar_new_primary);
    out += L",\n  \"toolbar_last_new\":" + std::to_wstring(toolbar_last_new);
    out += L",\n  \"toolbar_tools\":[";
    for (size_t i = 0; i < toolbar_tools.size(); ++i) {
        std::wstring escaped_tool;
        pulse::json::Escape(toolbar_tools[i], escaped_tool);
        if (i > 0) out += L",";
        out += L"\"" + escaped_tool + L"\"";
    }
    out += L"]";
    out += L",\n  \"toolbar_tools_v\":" + std::to_wstring(app::kToolbarToolsVersion);
    {
        // The row's other two zones: ids only, and only those still pinned.
        std::vector<std::wstring> zone_left = toolbar_view_left_tools;
        std::vector<std::wstring> zone_right = toolbar_view_right_tools;
        app::NormalizeToolbarZones(toolbar_tools, zone_left, zone_right);
        const auto write_zone = [&out](const wchar_t* key, const std::vector<std::wstring>& ids) {
            out += L",\n  \"";
            out += key;
            out += L"\":[";
            for (size_t i = 0; i < ids.size(); ++i) {
                std::wstring escaped_id;
                pulse::json::Escape(ids[i], escaped_id);
                if (i > 0) out += L",";
                out += L"\"" + escaped_id + L"\"";
            }
            out += L"]";
        };
        write_zone(L"toolbar_view_left_tools", zone_left);
        write_zone(L"toolbar_view_right_tools", zone_right);
    }
    out += L",\n  \"toolbar_suggested\":[";
    for (size_t i = 0; i < toolbar_suggested.size(); ++i) {
        std::wstring escaped_id;
        pulse::json::Escape(toolbar_suggested[i], escaped_id);
        if (i > 0) out += L",";
        out += L"\"" + escaped_id + L"\"";
    }
    out += L"]";
    out += L",\n  \"toolbar_show_sort\":";
    out += toolbar_show_sort ? L"true" : L"false";
    out += L",\n  \"toolbar_show_filter\":";
    out += toolbar_show_filter ? L"true" : L"false";
    out += L",\n  \"toolbar_show_group\":";
    out += toolbar_show_group ? L"true" : L"false";
    out += L",\n  \"toolbar_view_order\":[";
    const auto view_order = app::NormalizeToolbarViewOrder(toolbar_view_order);
    for (size_t i = 0; i < view_order.size(); ++i) {
        if (i) out += L",";
        out += L"\"" + view_order[i] + L"\"";
    }
    out += L"]";
    // Still written for an older Pulse, which knows only these five.
    out += L",\n  \"toolbar_pins\":" + std::to_wstring(app::LegacyPinsFromToolbarTools(toolbar_tools));
    out += L",\n  \"toolbar_selection\":[";
    for (size_t i = 0; i < toolbar_selection.size(); ++i) {
        std::wstring escaped_action;
        pulse::json::Escape(toolbar_selection[i], escaped_action);
        if (i > 0) out += L",";
        out += L"\"" + escaped_action + L"\"";
    }
    out += L"]";
    out += L",\n  \"selection_chip_cap\":" + std::to_wstring(selection_chip_cap);
    out += L",\n  \"toolbar_apps\":[";
    for (size_t i = 0; i < toolbar_apps.size(); ++i) {
        std::wstring escaped_app;
        pulse::json::Escape(toolbar_apps[i], escaped_app);
        if (i > 0) out += L",";
        out += L"\"" + escaped_app + L"\"";
    }
    out += L"]";
    // Only the separators of apps still pinned.
    std::vector<std::wstring> breaks;
    for (const auto& app : toolbar_app_breaks)
        for (const auto& pinned : toolbar_apps)
            if (_wcsicmp(app.c_str(), pinned.c_str()) == 0) { breaks.push_back(app); break; }
    if (!breaks.empty()) {
        out += L",\n  \"toolbar_app_breaks\":[";
        for (size_t i = 0; i < breaks.size(); ++i) {
            std::wstring escaped_break;
            pulse::json::Escape(breaks[i], escaped_break);
            if (i > 0) out += L",";
            out += L"\"" + escaped_break + L"\"";
        }
        out += L"]";
    }
    // Legacy three-level keys stay for older builds reading the same app.json.
    out += L",\n  \"wallpaper_look\":";
    out += std::to_wstring(wallpaper_look < 38 ? 0 : (wallpaper_look < 63 ? 1 : 2));
    {
        auto g = window_glass;
        g.Normalize();
        out += L",\n  \"window_glass_preset\":";
        out += std::to_wstring(g.preset);
        out += L",\n  \"window_glass_rate\":";
        out += std::to_wstring(g.rate);
        out += L",\n  \"window_glass_rate_mode_version\":1";
        out += L",\n  \"window_glass_opacity\":";
        out += std::to_wstring(g.opacity);
        out += L",\n  \"window_glass_thickness\":";
        out += std::to_wstring(g.thickness);
        out += L",\n  \"window_glass_dispersion\":";
        out += std::to_wstring(g.dispersion);
        out += L",\n  \"window_glass_glare\":";
        out += std::to_wstring(g.glare);
        out += L",\n  \"window_glass_angle\":";
        out += std::to_wstring(g.angle);
        out += L",\n  \"window_glass_frost\":";
        out += std::to_wstring(g.frost);
        out += L",\n  \"window_glass_menus\":";
        out += (g.menus ? L"true" : L"false");
        out += L",\n  \"window_glass_pointer\":";
        out += (g.pointer ? L"true" : L"false");
        out += L",\n  \"window_glass_battery\":";
        out += (g.battery ? L"true" : L"false");
        out += L",\n  \"window_glass_sync\":";
        out += (g.sync ? L"true" : L"false");
        out += L",\n  \"window_glass_custom\":";
        out += (g.custom ? L"true" : L"false");
        out += L",\n  \"window_glass_ior100\":";
        out += std::to_wstring(std::lround(g.ior * 100));
    }
    out += L",\n  \"wallpaper_blur\":";
    out += std::to_wstring(wallpaper_blur <= 0 ? 0 : (wallpaper_blur <= 21 ? 1 : 2));
    out += L",\n  \"panel_transparency\":" + std::to_wstring(wallpaper_look);
    out += L",\n  \"wallpaper_blur_px\":" + std::to_wstring(wallpaper_blur);
    out += L",\n  \"frame_transparency\":" + std::to_wstring(frame_transparency);
    out += L",\n  \"accent_rgb\":\"";
    {
        std::wstring escaped_accent;
        pulse::json::Escape(accent_rgb, escaped_accent);
        out += escaped_accent;
    }
    out += L"\",\n  \"accent_follow_system\":" + std::to_wstring(accent_follow_system);
    out += L",\n  \"custom_tag_colors\":[";
    for (size_t i = 0; i < custom_tag_colors.size(); ++i) {
        wchar_t hex[8]{};
        swprintf_s(hex, L"%06X", custom_tag_colors[i] & 0x00FFFFFFu);
        if (i > 0) out += L",";
        out += L"\"";
        out += hex;
        out += L"\"";
    }
    out += L"],\n  \"settings_discovery\":[";
    for (size_t i = 0; i < settings_discovery.size(); ++i) {
        std::wstring escaped;
        pulse::json::Escape(settings_discovery[i], escaped);
        if (i > 0) out += L",";
        out += L"\"" + escaped + L"\"";
    }
    out += L"],\n  \"recent_tags\":[";
    for (size_t i = 0; i < recent_tags.size(); ++i) {
        std::wstring escaped;
        pulse::json::Escape(recent_tags[i], escaped);
        if (i > 0) out += L",";
        out += L"\"" + escaped + L"\"";
    }
    out += L"],\n  \"extension_publish_trusted\":[";
    for (size_t i = 0; i < extension_publish_trusted.size(); ++i) {
        std::wstring escaped;
        pulse::json::Escape(extension_publish_trusted[i], escaped);
        if (i > 0) out += L",";
        out += L"\"" + escaped + L"\"";
    }
    for (const auto* list : {&extension_columns_hidden, &extension_column_widths}) {
        out += list == &extension_columns_hidden ? L"],\n  \"extension_columns_hidden\":["
                                                 : L"],\n  \"extension_column_widths\":[";
        for (size_t i = 0; i < list->size(); ++i) {
            std::wstring escaped;
            pulse::json::Escape((*list)[i], escaped);
            if (i > 0) out += L",";
            out += L"\"" + escaped + L"\"";
        }
    }
    out += L"],\n  \"picker_folders\":[";
    for (size_t i = 0; i < picker_folders.size(); ++i) {
        std::wstring escaped;
        pulse::json::Escape(picker_folders[i], escaped);
        if (i > 0) out += L",";
        out += L"\"" + escaped + L"\"";
    }
    out += L"],\n  \"shortcuts\":[";
    for (size_t i = 0; i < shortcuts.size(); ++i) {
        std::wstring escaped_line;
        pulse::json::Escape(shortcuts[i], escaped_line);
        if (i > 0) out += L",";
        out += L"\"" + escaped_line + L"\"";
    }
    out += L"],\n  \"duplicate_scan_scope\":";
    out += std::to_wstring(duplicate_scan_scope);
    out += L",\n  \"duplicate_scan_folder\":\"";
    {
        std::wstring escaped;
        pulse::json::Escape(duplicate_scan_folder, escaped);
        out += escaped;
    }
    out += L"\",\n  \"duplicate_scan_drive\":\"";
    {
        std::wstring escaped;
        pulse::json::Escape(duplicate_scan_drive, escaped);
        out += escaped;
    }
    out += L"\",\n  \"last_seen_version\":\"";
    {
        std::wstring escaped;
        pulse::json::Escape(last_seen_version, escaped);
        out += escaped;
    }
    out += L"\",\n  \"tray_dests\":\"";
    {
        std::wstring escaped;
        pulse::json::Escape(tray_dests, escaped);
        out += escaped;
    }
    out += L"\"";
    folder_views.AppendJson(out);
    folder_sorts.AppendJson(out);
    folder_groups.AppendJson(out);
    out += L"\n}\n";
    return out;
}

bool AppPrefs::FromJson(const std::wstring& json) {
    if (!pulse::json::ValidConfigObject(json)) return false;
    folder_views.ReadJson(json);
    folder_sorts.ReadJson(json);
    folder_groups.ReadJson(json);
    launch_on_startup = pulse::json::ExtractBool(json, L"launch_on_startup", false);
    keep_running_on_close = pulse::json::ExtractBool(json, L"keep_running_on_close", false);
    notify_icon_mode = pulse::json::ExtractInt(json, L"notify_icon_mode", 0);
    if (notify_icon_mode < 0 || notify_icon_mode > 2) notify_icon_mode = 0;
    open_folders_in_pulse = pulse::json::ExtractBool(json, L"open_folders_in_pulse", false);
    // Both old switches controlled the same observer. Only write the surviving key.
    take_over_explorer_windows = pulse::json::ExtractBool(json, L"take_over_explorer_windows", false) ||
        pulse::json::ExtractBool(json, L"integration_folders_compat", false);
    integration_configured = json.find(L"\"integration_enabled\"") != std::wstring::npos;
    integration_enabled = pulse::json::ExtractBool(json, L"integration_enabled", false);
    integration_folders = pulse::json::ExtractBool(json, L"integration_folders", true);
    integration_win_e = pulse::json::ExtractBool(json, L"integration_win_e", true);
    integration_this_pc = pulse::json::ExtractBool(json, L"integration_this_pc", true);
    integration_recycle_bin = pulse::json::ExtractBool(json, L"integration_recycle_bin", !integration_configured);
    shell_tag_menu = pulse::json::ExtractBool(json, L"shell_tag_menu", false);
    verify_copies = pulse::json::ExtractBool(json, L"verify_copies", false);
    show_status_performance = pulse::json::ExtractBool(json, L"show_status_performance", false);
    show_pinned_tab_names = pulse::json::ExtractBool(json, L"show_pinned_tab_names", true);
    list_smart_date = pulse::json::ExtractBool(json, L"list_smart_date", true);
    list_zebra_rows = pulse::json::ExtractBool(json, L"list_zebra_rows", true);
    list_tree_sticky = pulse::json::ExtractBool(json, L"list_tree_sticky", true);
    list_scroll_past_end = pulse::json::ExtractBool(json, L"list_scroll_past_end", true);
    list_size_bar = pulse::json::ExtractBool(json, L"list_size_bar", false);
    folder_size_auto = pulse::json::ExtractBool(json, L"folder_size_auto", true);
    photo_wall_auto = pulse::json::ExtractBool(json, L"photo_wall_auto", false);
    photo_wall_hint = pulse::json::ExtractBool(json, L"photo_wall_hint", true);
    list_tag_name_color = pulse::json::ExtractBool(json, L"list_tag_name_color", false);
    list_selection_outline = pulse::json::ExtractBool(json, L"list_selection_outline", false);
    list_thumbnail_badges = pulse::json::ExtractBool(json, L"list_thumbnail_badges", true);
    folder_card_style = pulse::json::ExtractBool(json, L"folder_card_style", false);
    folder_card_preset = pulse::json::ExtractInt(json, L"folder_card_preset", 0);
    if (folder_card_preset < 0 || folder_card_preset > 7) folder_card_preset = 0;
    folder_card_photos = pulse::json::ExtractBool(json, L"folder_card_photos", true);
    folder_card_tags = pulse::json::ExtractBool(json, L"folder_card_tags", true);
    folder_card_fan = pulse::json::ExtractBool(json, L"folder_card_fan", true);
    folder_card_glass = pulse::json::ExtractInt(json, L"folder_card_glass", 55);
    if (folder_card_glass < 0 || folder_card_glass > 100) folder_card_glass = 55;
    ReadBrowserMediaPrefs(json, media_columns, media_views);
    list_mtime_hint = std::clamp(pulse::json::ExtractInt(json, L"list_mtime_hint", 1), 0, 3);
    list_mtime_range = ui::ClampMtimeRange(pulse::json::ExtractInt(json, L"list_mtime_range", 7));
    list_mtime_palette = std::clamp(pulse::json::ExtractInt(json, L"list_mtime_palette", 0), 0, ui::kMtimePaletteCount - 1);
    list_mtime_fade = pulse::json::ExtractBool(json, L"list_mtime_fade", true);
    list_mtime_tree = pulse::json::ExtractBool(json, L"list_mtime_tree", true);
    list_mtime_other_views = pulse::json::ExtractBool(json, L"list_mtime_other_views", true);
    list_icon_folder_size = pulse::json::ExtractBool(json, L"list_icon_folder_size", true);
    list_mtime_bold = pulse::json::ExtractBool(json, L"list_mtime_bold", true);
    list_mtime_flash = pulse::json::ExtractBool(json, L"list_mtime_flash", true);
    sync_onedrive = pulse::json::ExtractBool(json, L"sync_onedrive", true);
    sync_svn = pulse::json::ExtractBool(json, L"sync_svn", true);
    git_plain_terms = pulse::json::ExtractBool(json, L"git_plain_terms", true);
    single_click_open = pulse::json::ExtractBool(json, L"single_click_open", false);
    double_click_interval_ms = NormalizeDoubleClickInterval(pulse::json::ExtractInt(json, L"double_click_interval_ms", 0));
    name_highlight = std::clamp(pulse::json::ExtractInt(json, L"name_highlight", 0), 0, 1);
    hover_select = pulse::json::ExtractBool(json, L"hover_select", false);
    item_checkboxes = pulse::json::ExtractBool(json, L"item_checkboxes", false);
    vertical_tabs = pulse::json::ExtractBool(json, L"vertical_tabs", false);
    tab_active_style = std::clamp(pulse::json::ExtractInt(json, L"tab_active_style", 0), 0, 1);
    tab_layout = std::clamp(pulse::json::ExtractInt(json, L"tab_layout", 0), 0, 2);
    tab_max_rows = std::clamp(pulse::json::ExtractInt(json, L"tab_max_rows", 3), 2, 4);
    tab_overflow_list = pulse::json::ExtractBool(json, L"tab_overflow_list", false);
    favorites_bar = pulse::json::ExtractBool(json, L"favorites_bar", false);
    favorites_bar_icon_only = pulse::json::ExtractBool(json, L"favorites_bar_icon_only", false);
    tray_hide_when_empty = pulse::json::ExtractBool(json, L"tray_hide_when_empty", false);
    shelf_shake_enabled = pulse::json::ExtractBool(json, L"shelf_shake_enabled", true);
    shelf_shake_sensitivity = std::clamp(pulse::json::ExtractInt(json, L"shelf_shake_sensitivity", 1), 0, 2);
    shelf_summon_pos = std::clamp(pulse::json::ExtractInt(json, L"shelf_summon_pos", 0), 0, 2);
    shelf_auto_hide = pulse::json::ExtractBool(json, L"shelf_auto_hide", true);
    shelf_has_last_pos = pulse::json::ExtractBool(json, L"shelf_has_last_pos", false);
    shelf_last_x = pulse::json::ExtractInt(json, L"shelf_last_x", 0);
    shelf_last_y = pulse::json::ExtractInt(json, L"shelf_last_y", 0);
    shelf_pinned = pulse::json::ExtractBool(json, L"shelf_pinned", false);
    shelf_view_grid = pulse::json::ExtractBool(json, L"shelf_view_grid", true);
    sidebar_collapsed = pulse::json::ExtractBool(json, L"sidebar_collapsed", false);
    folder_sort_mode = pulse::json::ExtractInt(json, L"folder_sort_mode", 0);
    if (folder_sort_mode < 0 || folder_sort_mode > 2) folder_sort_mode = 0;
    details_columns = ui::NormalizeDetailsColumns(static_cast<uint32_t>(pulse::json::ExtractInt(
        json, L"details_columns", static_cast<int>(ui::kDetailsColumnsDefault))));
    // v2 added 状态 (cloud folders only) to the default set; masks saved
    // before it existed get it switched on once.
    if (pulse::json::ExtractInt(json, L"details_columns_v", 1) < 2)
        details_columns |= ui::kDetailsColumnStatus;
    // Absent before column reordering existed: the classic order.
    details_column_order = ui::ParseDetailsColumnOrder(pulse::json::ExtractString(
        json, L"details_column_order", ui::FormatDetailsColumnOrder(ui::kDetailsColumnOrderDefault)));
    startup_open = pulse::json::ExtractInt(json, L"startup_open", 0) == 1 ? 1 : 0;
    new_tab_open = pulse::json::ExtractInt(json, L"new_tab_open", 0) == 1 ? 1 : 0;
    open_pulse_icon = pulse::json::ExtractInt(json, L"open_pulse_icon", 0);
    if (open_pulse_icon < 0 || open_pulse_icon > 2) open_pulse_icon = 0;
    open_this_pc = pulse::json::ExtractInt(json, L"open_this_pc", 0);
    if (open_this_pc < 0 || open_this_pc > 1) open_this_pc = 0;
    open_win_e = pulse::json::ExtractInt(json, L"open_win_e", 0);
    if (open_win_e < 0 || open_win_e > 2) open_win_e = 0;
    new_window_shows = pulse::json::ExtractInt(json, L"new_window_shows", 2);
    if (new_window_shows < 0 || new_window_shows > 2) new_window_shows = 2;
    arrange_gap = pulse::json::ExtractInt(json, L"arrange_gap", 0);
    if (arrange_gap < 0 || arrange_gap > 1) arrange_gap = 0;
    arrange_include_minimized = pulse::json::ExtractBool(json, L"arrange_include_minimized", false);
    external_open = pulse::json::ExtractInt(json, L"external_open", 0);
    if (external_open < 0 || external_open > 2) external_open = 0;
    // Missing key = preferences saved before the setting existed: keep their behavior.
    close_window_with_last_tab = pulse::json::ExtractBool(json, L"close_window_with_last_tab", false);
    close_tab_on_double_click = pulse::json::ExtractBool(json, L"close_tab_on_double_click", false);
    sidebar_new_tab = pulse::json::ExtractBool(json, L"sidebar_new_tab", false);
    dim_inactive_panes = pulse::json::ExtractBool(json, L"dim_inactive_panes", true);
    // Migrate the earlier boolean switch: it selected the wide layout.
    const int icon_style = pulse::json::ExtractInt(json, L"context_menu_icon_style", -1);
    if (icon_style >= 0 && icon_style <= 2)
        context_menu_icon_style = icon_style;
    else
        context_menu_icon_style = pulse::json::ExtractBool(json, L"context_menu_large_icons", false) ? 1 : 0;
    confirm_recycle_delete = pulse::json::ExtractBool(json, L"confirm_recycle_delete", false);
    start_in_tray = pulse::json::ExtractBool(json, L"start_in_tray", false);
    lan_discovery = pulse::json::ExtractBool(json, L"lan_discovery", true);
    network_recent_enabled = pulse::json::ExtractBool(json, L"network_recent_enabled", true);
    recent_items_enabled = pulse::json::ExtractBool(json, L"recent_items_enabled", true);
    show_hidden_shares = pulse::json::ExtractBool(json, L"show_hidden_shares", false);
    lan_cache_mode = std::clamp(pulse::json::ExtractInt(json, L"lan_cache_mode", 0), 0, 2);
    home_folder = pulse::json::ExtractString(json, L"home_folder");
    text_render = pulse::json::ExtractInt(json, L"text_render", 0);
    if (text_render < 0 || text_render > 2) text_render = 0;
    ui_font_scale = NormalizeUiFontScale(pulse::json::ExtractInt(json, L"ui_font_scale", 100));
    search_pinyin = pulse::json::ExtractBool(json, L"search_pinyin", true);
    search_enabled = pulse::json::ExtractBool(json, L"search_enabled", true);
    global_search_enabled = pulse::json::ExtractBool(json, L"global_search_enabled", false);
    const int modifiers = pulse::json::ExtractInt(json, L"global_search_modifiers", 1);
    const int key = pulse::json::ExtractInt(json, L"global_search_key", 32);
    global_search_modifiers = modifiers > 0 && modifiers <= 15 ? static_cast<uint32_t>(modifiers) : 1;
    global_search_key = key > 0 && key <= 254 ? static_cast<uint32_t>(key) : 32;
    global_search_width = std::clamp(pulse::json::ExtractInt(json, L"global_search_width", 0), 0, 4000);
    global_search_height = std::clamp(pulse::json::ExtractInt(json, L"global_search_height", 0), 0, 4000);
    global_search_positioned = pulse::json::ExtractBool(json, L"global_search_positioned", false);
    global_search_x = std::clamp(pulse::json::ExtractInt(json, L"global_search_x", 0), -1000000, 1000000);
    global_search_y = std::clamp(pulse::json::ExtractInt(json, L"global_search_y", 0), -1000000, 1000000);
    global_search_double_ctrl = pulse::json::ExtractBool(json, L"global_search_double_ctrl", true);
    dialog_jump_bar = pulse::json::ExtractBool(json, L"dialog_jump_bar", true);
    dialog_jump_auto = pulse::json::ExtractBool(json, L"dialog_jump_auto", false);
    dialog_adaptive_legacy = pulse::json::ExtractBool(json, L"dialog_adaptive_legacy", true);
    jump_history = pulse::json::ExtractBool(json, L"jump_history", true);
    global_search_apps = pulse::json::ExtractBool(json, L"global_search_apps", true);
    global_search_apps_first = pulse::json::ExtractBool(json, L"global_search_apps_first", false);
    global_search_sort = std::clamp(pulse::json::ExtractInt(json, L"global_search_sort", 0), 0, 5);
    global_search_sort_desc = pulse::json::ExtractBool(json, L"global_search_sort_desc", false);
    global_search_folders = std::clamp(pulse::json::ExtractInt(json, L"global_search_folders", 0), 0, 2);
    global_search_group = std::clamp(pulse::json::ExtractInt(json, L"global_search_group", 0), 0, 5);
    {
        const int gap = pulse::json::ExtractInt(json, L"global_search_double_ctrl_ms", 300);
        global_search_double_ctrl_ms = gap == 200 || gap == 400 ? gap : 300;
    }
    show_hidden_files = pulse::json::ExtractBool(json, L"show_hidden_files", false);
    show_file_extensions = pulse::json::ExtractBool(json, L"show_file_extensions", true);
    show_protected_os_files = pulse::json::ExtractBool(json, L"show_protected_os_files", false);
    // Files from before blank_click_action carry only the on/off flag (= back).
    blank_click_action = NormalizeBlankClickAction(pulse::json::ExtractInt(json, L"blank_click_action",
        pulse::json::ExtractBool(json, L"blank_click_go_back", false) ? kBlankClickBack : kBlankClickOff));
    preview_trigger = NormalizePreviewTrigger(
        pulse::json::ExtractInt(json, L"preview_trigger", kPreviewTriggerHover));
    hover_preview_delay_ms = NormalizeHoverPreviewDelay(
        pulse::json::ExtractInt(json, L"hover_preview_delay_ms", 500));
    hover_card_size = NormalizeHoverCardSize(
        pulse::json::ExtractInt(json, L"hover_card_size", kHoverCardMedium));
    preview_size = NormalizePreviewSize(pulse::json::ExtractInt(json, L"preview_size", kPreviewSizeFit));
    preview_remember_size = pulse::json::ExtractBool(json, L"preview_remember_size", true);
    preview_rect_x = pulse::json::ExtractInt(json, L"preview_rect_x", 0);
    preview_rect_y = pulse::json::ExtractInt(json, L"preview_rect_y", 0);
    preview_rect_w = (std::max)(0, pulse::json::ExtractInt(json, L"preview_rect_w", 0));
    preview_rect_h = (std::max)(0, pulse::json::ExtractInt(json, L"preview_rect_h", 0));
    preview_space_closes = pulse::json::ExtractBool(json, L"preview_space_closes", true);
    global_quick_look_space = pulse::json::ExtractBool(json, L"global_quick_look_space", true);
    preview_loop = NormalizePreviewLoop(pulse::json::ExtractInt(json, L"preview_loop", kPreviewLoopAnimations));
    hold_preview_ms = NormalizeHoldPreview(pulse::json::ExtractInt(json, L"hold_preview_ms", 0));
    preview_key_hint_left = std::clamp(pulse::json::ExtractInt(json, L"preview_key_hint_left", 3), 0, 3);
    preview_prefer_system = pulse::json::ExtractBool(json, L"preview_prefer_system", false);
    preview_volume_percent = std::clamp(pulse::json::ExtractInt(json, L"preview_volume_percent", 100), 0, 100);
    preview_muted = pulse::json::ExtractBool(json, L"preview_muted", false);
    preview_immersive = pulse::json::ExtractBool(json, L"preview_immersive", true);
    preview_filmstrip_collapsed = pulse::json::ExtractBool(json, L"preview_filmstrip_collapsed", false);
    change_tracking_enabled = pulse::json::ExtractBool(json, L"change_tracking_enabled", false);
    change_tracking_days = pulse::json::ExtractInt(json, L"change_tracking_days", 7);
    if (change_tracking_days != 1 && change_tracking_days != 3 && change_tracking_days != 7)
        change_tracking_days = 7;
    theme_mode = pulse::json::ExtractInt(json, L"theme_mode", -1);
    if (theme_mode < -1 || theme_mode > 2) theme_mode = -1;
    ui_mode = pulse::json::ExtractString(json, L"ui_mode", L"pro");
    if (ui_mode != L"zen" && ui_mode != L"standard" && ui_mode != L"pro") ui_mode = L"pro";
    ui_sidebar_mode = std::clamp(pulse::json::ExtractInt(json, L"ui_sidebar", 0), 0, 2);
    ui_sidebar_side = std::clamp(pulse::json::ExtractInt(json, L"ui_sidebar_side", 0), 0, 1);
    ui_sidebar_full = pulse::json::ExtractBool(json, L"ui_sidebar_full", false);
    ui_panel_cards = pulse::json::ExtractBool(json, L"ui_panel_cards", false);
    ui_address_title = pulse::json::ExtractBool(json, L"ui_address_title", false);
    ui_details_dock = std::clamp(pulse::json::ExtractInt(json, L"ui_details_dock", 0), 0, 1);
    details_bottom_height = std::clamp(pulse::json::ExtractInt(json, L"details_bottom_height", 240), 140, 4000);
    ui_extension_dock = std::clamp(pulse::json::ExtractInt(json, L"ui_extension_dock", 0), 0, 1);
    ui_sidebar_lite = pulse::json::ExtractBool(json, L"ui_sidebar_lite", false);
    ui_show_tabs = pulse::json::ExtractBool(json, L"ui_tabs", true);
    ui_address_in_title = pulse::json::ExtractBool(json, L"ui_address_in_title", false);
    ui_command_mode = std::clamp(pulse::json::ExtractInt(json, L"ui_commands", 0), 0, 2);
    ui_command_dock = std::clamp(pulse::json::ExtractInt(json, L"ui_command_dock", 0), 0, 1);
    ui_toolbar_labels = pulse::json::ExtractBool(json, L"ui_toolbar_labels", true);
    ui_show_title_brand = pulse::json::ExtractBool(json, L"ui_show_title_brand", true);
    ui_status_bar = pulse::json::ExtractBool(json, L"ui_status_bar", true);
    ui_selection_float = pulse::json::ExtractBool(json, L"ui_selection_float", false);
    // A profile from before ui_radius: its 大圆角 was 4 DIP.
    ui_radius = ui::SnapUiMetric(3, pulse::json::ExtractInt(json, L"ui_radius",
                                                         pulse::json::ExtractBool(json, L"ui_rounded", false) ? 4 : 0));
    ui_title_buttons = NormalizeTitleButtons(
        pulse::json::ExtractString(json, L"ui_title_buttons", L"win,layout,settings,|,theme,-ai"));
    ui_status_items = NormalizeStatusItems(
        pulse::json::ExtractString(json, L"ui_status_items", std::wstring(kStatusItemsDefault)));
    ui_theme = pulse::json::ExtractString(json, L"ui_theme", L"");
    if (ui_theme.size() > 160 || ui_theme.find(L'/') == std::wstring::npos) ui_theme.clear();  // "package/theme"
    ui_icon_theme = pulse::json::ExtractString(json, L"ui_icon_theme", L"");
    if (ui_icon_theme.size() > 160 || ui_icon_theme.find(L'/') == std::wstring::npos) ui_icon_theme.clear();  // "package/icon-theme"
    ui_command_icons = pulse::json::ExtractString(json, L"ui_command_icons", L"");
    if (ui_command_icons != L"pulse" && (ui_command_icons.size() > 160 || ui_command_icons.find(L'/') == std::wstring::npos))
        ui_command_icons.clear();  // "package/theme"
    ui_theme_accent = pulse::json::ExtractString(json, L"ui_theme_accent", L"");
    if (uint32_t rgb = 0; !ParseAccentRgb(ui_theme_accent, rgb)) ui_theme_accent.clear();
    // 微调: -1 (or anything out of range) follows the theme pack.
    const auto look_choice = [&json](const wchar_t* key, int hi) {
        const int v = pulse::json::ExtractInt(json, key, -1);
        return v >= 0 && v <= hi ? v : -1;
    };
    ui_contrast = look_choice(L"ui_contrast", 2);
    ui_selection_style = look_choice(L"ui_selection_style", 2);
    ui_tab_style = look_choice(L"ui_tab_style", 2);
    ui_icon_two_tone = look_choice(L"ui_icon_two_tone", 1);
    ui_icon_stroke = pulse::json::ExtractInt(json, L"ui_icon_stroke", -1);
    ui_icon_stroke = ui_icon_stroke < 0 ? -1 : pulse::ui::NormalizeLookIconStroke(ui_icon_stroke);
    ui_saved_layouts.clear();
    for (auto& layout : pulse::json::ExtractStringArray(json, L"ui_saved_layouts"))
        if (ui_saved_layouts.size() < 8 && layout.size() <= 16384 && layout.find(L"\"pulseUiProfile\"") != std::wstring::npos)
            ui_saved_layouts.push_back(std::move(layout));
    ui_layout_source = pulse::json::ExtractString(json, L"ui_layout_source", L"");
    if (!(ui_layout_source.starts_with(L"pack:") && ui_layout_source.size() <= 200) &&
        !(ui_layout_source.starts_with(L"saved:") &&
          static_cast<size_t>(_wtoi(ui_layout_source.c_str() + 6)) < ui_saved_layouts.size()))
        ui_layout_source.clear();
    language =pulse::json::ExtractString(json, L"language", L"system");
    if (language != L"system" && language != L"zh-CN" && language != L"zh-TW" &&
        language != L"en-US")
        language = L"system";
    window_glass = ParseWindowGlassSettings(json);
    window_effect = pulse::json::ExtractString(json, L"window_effect", L"mica-alt");
    if (window_effect == L"dwm-blur") window_effect = L"acrylic-material";
    else if (window_effect.empty()) window_effect = L"mica-alt";
    menu_acrylic = pulse::json::ExtractBool(json, L"menu_acrylic", true);
    background_image = pulse::json::ExtractString(json, L"background_image");
    row_height = pulse::json::ExtractInt(json, L"row_height", 34);
    sidebar_width = pulse::json::ExtractInt(json, L"sidebar_width", 224);
    ui_search_width = pulse::json::ExtractInt(json, L"ui_search_width", 0);
    if (ui_search_width != 0) ui_search_width = ui::SnapUiMetric(2, ui_search_width);
    ui_spacing = ui::SnapUiMetric(4, pulse::json::ExtractInt(json, L"ui_spacing", ui::kUiSpacingDefault));
    ui_bar_height = ui::SnapUiMetric(5, pulse::json::ExtractInt(json, L"ui_bar_height", ui::kUiBarHeightDefault));
    // The stored value is the user's intent; the window caps it while drawing.
    if (sidebar_width < static_cast<int>(ui::kSidebarMinWidthDip) ||
        sidebar_width > static_cast<int>(ui::kPanelWidthMaxDip)) sidebar_width = 224;
    address_search_current = pulse::json::ExtractInt(json, L"address_search_current", 0) != 0;
    address_search_content = pulse::json::ExtractInt(json, L"address_search_content", 0) != 0;
    content_scope = pulse::json::ExtractInt(json, L"content_scope", 0);
    if (content_scope < 0 || content_scope > 2) content_scope = 0;
    if (row_height < 24 || row_height > 48) row_height = 34;
    tray_icon_size = pulse::json::ExtractInt(json, L"tray_icon_size", 48);
    show_hints = pulse::json::ExtractBool(json, L"show_hints", true);
    status_hints_learned = pulse::json::ExtractBool(json, L"status_hints_learned", false);
    auto_check_updates = pulse::json::ExtractBool(json, L"auto_check_updates", true);
    const int seen = pulse::json::ExtractInt(json, L"tips_seen", 0);
    tips_seen = seen > 0 ? static_cast<uint32_t>(seen) : 0u;
    const int new_primary = pulse::json::ExtractInt(json, L"toolbar_new_primary", 0);
    toolbar_new_primary = new_primary >= 0 && new_primary <= 2 ? new_primary : 0;
    toolbar_last_new = pulse::json::ExtractInt(json, L"toolbar_last_new", 0) == 1 ? 1 : 0;
    toolbar_suggested.clear();
    for (auto& id : pulse::json::ExtractStringArray(json, L"toolbar_suggested"))
        if (app::IsNativeToolbarTool(id) && toolbar_suggested.size() < 512) toolbar_suggested.push_back(std::move(id));
    if (json.find(L"\"toolbar_tools\"") != std::wstring::npos) {
        toolbar_tools = app::NormalizeToolbarTools(pulse::json::ExtractStringArray(json, L"toolbar_tools"));
        if (pulse::json::ExtractInt(json, L"toolbar_tools_v", 1) < app::kToolbarToolsVersion)
            toolbar_tools = app::UpgradeToolbarTools(toolbar_tools);
    } else {
        const int pins = pulse::json::ExtractInt(json, L"toolbar_pins", 0);
        toolbar_tools = app::UpgradeToolbarTools(
            app::ToolbarToolsFromLegacyPins(pins > 0 ? static_cast<uint32_t>(pins) : 0u));
    }
    toolbar_view_left_tools.clear();
    toolbar_view_right_tools.clear();
    if (json.find(L"\"toolbar_view_left_tools\"") != std::wstring::npos ||
        json.find(L"\"toolbar_view_right_tools\"") != std::wstring::npos) {
        toolbar_view_left_tools = pulse::json::ExtractStringArray(json, L"toolbar_view_left_tools");
        toolbar_view_right_tools = pulse::json::ExtractStringArray(json, L"toolbar_view_right_tools");
    } else {
        // A prefs file from before the three zones: the ::right marker splits
        // into the left-of-the-views zone, where those pins used to sit.
        toolbar_tools = app::NormalizeToolbarTools(app::TakeToolbarLegacyRight(toolbar_tools, toolbar_view_left_tools));
    }
    app::NormalizeToolbarZones(toolbar_tools, toolbar_view_left_tools, toolbar_view_right_tools);
    toolbar_show_sort = pulse::json::ExtractBool(json, L"toolbar_show_sort", true);
    toolbar_show_filter = pulse::json::ExtractBool(json, L"toolbar_show_filter", true);
    toolbar_show_group = pulse::json::ExtractBool(json, L"toolbar_show_group", true);
    toolbar_view_order = app::NormalizeToolbarViewOrder(pulse::json::ExtractStringArray(json, L"toolbar_view_order"));
    toolbar_selection = json.find(L"\"toolbar_selection\"") != std::wstring::npos
        ? app::NormalizeToolbarSelection(pulse::json::ExtractStringArray(json, L"toolbar_selection"))
        : app::DefaultToolbarSelection();
    // Before 1.0.63 固定到… was a fixed slot after the list: it stays there once.
    if (json.find(L"\"selection_chip_cap\"") == std::wstring::npos &&
        std::find(toolbar_selection.begin(), toolbar_selection.end(), L"pin_to") == toolbar_selection.end())
        toolbar_selection.emplace_back(L"pin_to");
    selection_chip_cap = std::clamp(pulse::json::ExtractInt(json, L"selection_chip_cap", app::kSelectionChipCapDefault),
                                    app::kSelectionChipCapMin, app::kSelectionChipCapMax);
    shortcuts.clear();
    for (auto& line : pulse::json::ExtractStringArray(json, L"shortcuts"))
        if (!line.empty() && line.size() < 200 && shortcuts.size() < 128) shortcuts.push_back(std::move(line));
    toolbar_apps.clear();
    for (auto& app : pulse::json::ExtractStringArray(json, L"toolbar_apps")) {
        if (app.empty() || toolbar_apps.size() >= 8) continue;   // app::kMaxToolbarApps
        bool pinned = false;
        for (const auto& kept : toolbar_apps) pinned = pinned || _wcsicmp(kept.c_str(), app.c_str()) == 0;
        if (!pinned) toolbar_apps.push_back(std::move(app));
    }
    toolbar_app_breaks.clear();
    for (auto& app : pulse::json::ExtractStringArray(json, L"toolbar_app_breaks")) {
        bool pinned = false;
        for (const auto& kept : toolbar_apps) pinned = pinned || _wcsicmp(kept.c_str(), app.c_str()) == 0;
        if (pinned) toolbar_app_breaks.push_back(std::move(app));
    }
    if (tray_icon_size < 32 || tray_icon_size > 64) tray_icon_size = 48;
    {
        // Continuous values; migrate the former 0/1/2 levels when absent.
        static constexpr int kLookLevels[] = {25, 50, 75};
        static constexpr int kBlurLevels[] = {0, 14, 28};
        int legacy = pulse::json::ExtractInt(json, L"wallpaper_look", 1);
        if (legacy < 0 || legacy > 2) legacy = 1;
        wallpaper_look = pulse::json::ExtractInt(json, L"panel_transparency", kLookLevels[legacy]);
        if (wallpaper_look < 0 || wallpaper_look > 90) wallpaper_look = kLookLevels[legacy];
        legacy = pulse::json::ExtractInt(json, L"wallpaper_blur", 1);
        if (legacy < 0 || legacy > 2) legacy = 1;
        wallpaper_blur = pulse::json::ExtractInt(json, L"wallpaper_blur_px", kBlurLevels[legacy]);
        if (wallpaper_blur < 0 || wallpaper_blur > 40) wallpaper_blur = kBlurLevels[legacy];
        frame_transparency = pulse::json::ExtractInt(json, L"frame_transparency", 10);
        if (frame_transparency < 0 || frame_transparency > 100) frame_transparency = 10;
    }
    accent_rgb = pulse::json::ExtractString(json, L"accent_rgb");
    accent_follow_system = pulse::json::ExtractInt(json, L"accent_follow_system", 0) != 0;
    uint32_t accent_parsed = 0;
    if (!accent_rgb.empty() && ParseAccentRgb(accent_rgb, accent_parsed)) {
        wchar_t hex[8]{};
        swprintf_s(hex, L"%06X", accent_parsed);
        accent_rgb = hex;
    } else {
        accent_rgb.clear();
    }
    custom_tag_colors.clear();
    for (const std::wstring& entry :
         pulse::json::ExtractStringArray(json, L"custom_tag_colors")) {
        const wchar_t* text = entry.c_str();
        if (*text == L'#') ++text;
        wchar_t* end = nullptr;
        const unsigned long v = wcstoul(text, &end, 16);
        if (end && *end == L'\0' && v <= 0xFFFFFFul && wcslen(text) == 6)
            custom_tag_colors.push_back(static_cast<uint32_t>(v));
    }
    settings_discovery.clear();
    for (auto& entry : pulse::json::ExtractStringArray(json, L"settings_discovery")) {
        if (settings_discovery.size() >= 31) break;
        if (entry.size() <= 4096) settings_discovery.push_back(std::move(entry));
    }
    recent_tags = pulse::json::ExtractStringArray(json, L"recent_tags");
    if (recent_tags.size() > 5) recent_tags.resize(5);
    extension_publish_trusted = pulse::json::ExtractStringArray(json, L"extension_publish_trusted");
    if (extension_publish_trusted.size() > 64) extension_publish_trusted.resize(64);
    extension_columns_hidden = pulse::json::ExtractStringArray(json, L"extension_columns_hidden");
    if (extension_columns_hidden.size() > 128) extension_columns_hidden.resize(128);
    extension_column_widths = pulse::json::ExtractStringArray(json, L"extension_column_widths");
    if (extension_column_widths.size() > 128) extension_column_widths.resize(128);
    picker_folders = pulse::json::ExtractStringArray(json, L"picker_folders");
    std::erase_if(picker_folders, [](const std::wstring& line) {
        const size_t bar = line.find(L'|');
        return bar == 0 || bar == std::wstring::npos || bar + 1 == line.size();
    });
    if (picker_folders.size() > kPickerFolderLimit) picker_folders.resize(kPickerFolderLimit);
    duplicate_scan_scope = pulse::json::ExtractInt(json, L"duplicate_scan_scope", 0);
    if (duplicate_scan_scope < 0 || duplicate_scan_scope > 2) duplicate_scan_scope = 0;
    duplicate_scan_folder = pulse::json::ExtractString(json, L"duplicate_scan_folder");
    duplicate_scan_drive = pulse::json::ExtractString(json, L"duplicate_scan_drive");
    last_seen_version = pulse::json::ExtractString(json, L"last_seen_version");
    tray_dests = pulse::json::ExtractString(json, L"tray_dests");
    return true;
}

bool AppPrefs::StoreBackgroundImage(const std::wstring& source_path) {
    if (source_path.empty()) return false;
    const std::wstring dir = GetPulseDataDir();
    if (dir.empty() || load_failed) return false;
    const wchar_t* ext = PathFindExtensionW(source_path.c_str());
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(dir.c_str(), L"pwp", 0, temporary)) return false;
    const std::wstring staged = temporary;
    const std::wstring dest = staged + ((ext && ext[0]) ? ext : L".img");
    if (!CopyFileW(source_path.c_str(), staged.c_str(), FALSE) ||
        !MoveFileExW(staged.c_str(), dest.c_str(), MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(staged.c_str());
        return false;
    }
    const std::wstring previous = background_image;
    background_image = dest;
    if (!Save()) {
        background_image = previous;
        DeleteFileW(dest.c_str());
        return false;
    }
    if (IsStoredWallpaper(previous, dir)) DeleteFileW(previous.c_str());
    return true;
}

void AppPrefs::ClearBackgroundImage() {
    const std::wstring dir = GetPulseDataDir();
    if (IsStoredWallpaper(background_image, dir)) DeleteFileW(background_image.c_str());
    background_image.clear();
}

namespace {
// The HKCU Run command for Pulse, or empty when there is none.
std::wstring ReadRunCommand() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return {};
    wchar_t value[1024] = {};
    DWORD bytes = sizeof(value) - sizeof(wchar_t);
    DWORD type = 0;
    const LONG st = RegQueryValueExW(key, kRunValue, nullptr, &type,
                                     reinterpret_cast<LPBYTE>(value), &bytes);
    RegCloseKey(key);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return {};
    return value;
}
} // namespace

bool AppPrefs::ReadLaunchOnStartup() const {
    return !ReadRunCommand().empty();
}

bool AppPrefs::ApplyLaunchOnStartup(bool on) {
    launch_on_startup = on;
    if (!persist) return true;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return false;
    LONG st = ERROR_SUCCESS;
    if (on) {
        const std::wstring exe = ExePath();
        if (exe.empty()) { RegCloseKey(key); return false; }
        // --startup tells a sign-in launch apart (start_in_tray).
        const std::wstring cmd = StartupCommandLine(exe);
        st = RegSetValueExW(key, kRunValue, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(cmd.c_str()),
                            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        st = RegDeleteValueW(key, kRunValue);
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return st == ERROR_SUCCESS;
}

std::wstring FolderOpenCommandLine(const std::wstring& exe) {
    if (exe.empty()) return {};
    return L"\"" + exe + L"\" \"%1\"";
}

bool FolderOpenCommandIsOurs(const std::wstring& command, const std::wstring& exe) {
    return ShellCommandTargetsExecutable(command, exe);
}

bool AppPrefs::ReadFolderOpen() const {
    return ReadShellIntegration(ShellIntegrationKind::Folders, ExePath());
}

bool AppPrefs::ReadIntegrationResidual() const {
    const std::wstring exe = ExePath();
    return HasLegacyShellIntegrationResidue() ||
           HasShellIntegrationOwnership(ShellIntegrationKind::Folders, exe) ||
           HasShellIntegrationOwnership(ShellIntegrationKind::WinE, exe) ||
           HasShellIntegrationOwnership(ShellIntegrationKind::ThisPc, exe) ||
           HasShellIntegrationOwnership(ShellIntegrationKind::RecycleBin, exe);
}

bool AppPrefs::ReadIntegrationIncomplete() const {
    if (HasLegacyShellIntegrationResidue()) return true;
    const std::wstring exe = ExePath();
    for (const auto kind : {ShellIntegrationKind::Folders, ShellIntegrationKind::WinE, ShellIntegrationKind::ThisPc,
                            ShellIntegrationKind::RecycleBin})
        if (HasShellIntegrationOwnership(kind, exe) && !ReadShellIntegration(kind, exe)) return true;
    return false;
}

std::wstring AppPrefs::ReadIntegrationOtherExe() const {
    // Only another pulse.exe counts; anything else is drift, not a second copy.
    const std::wstring exe = ExePath();
    for (const auto kind : {ShellIntegrationKind::Folders, ShellIntegrationKind::ThisPc, ShellIntegrationKind::WinE}) {
        const std::wstring target = ShellIntegrationCommandExecutable(kind);
        if (target.empty() || ShellCommandTargetsExecutable(L"\"" + target + L"\"", exe)) continue;
        const size_t slash = target.find_last_of(L"\\/");
        const std::wstring name = slash == std::wstring::npos ? target : target.substr(slash + 1);
        if (CompareStringOrdinal(name.c_str(), -1, L"pulse.exe", -1, TRUE) == CSTR_EQUAL) return target;
    }
    return {};
}

bool AppPrefs::ApplyFolderOpen(bool on, bool compatibility_upgrade) {
    if (!persist) { open_folders_in_pulse = on; return true; }
    const bool ok = ApplyShellIntegration(ShellIntegrationKind::Folders, ExePath(), on, compatibility_upgrade);
    open_folders_in_pulse = ReadFolderOpen();
    integration_residual = ReadIntegrationResidual();
    integration_incomplete = ReadIntegrationIncomplete();
    integration_other_exe = ReadIntegrationOtherExe();
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok && open_folders_in_pulse == on;
}

bool AppPrefs::ReadWinE() const {
    return ReadShellIntegration(ShellIntegrationKind::WinE, ExePath());
}

bool AppPrefs::ApplyWinE(bool on) {
    if (!persist) { take_over_win_e = on; return true; }
    const bool ok = ApplyShellIntegration(ShellIntegrationKind::WinE, ExePath(), on);
    take_over_win_e = ReadWinE();
    integration_residual = ReadIntegrationResidual();
    integration_incomplete = ReadIntegrationIncomplete();
    integration_other_exe = ReadIntegrationOtherExe();
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok && take_over_win_e == on;
}
int MenuRowHeightDip(int list_row_height) noexcept {
    // Menus sit a step tighter than the list they open from.
    return std::clamp(list_row_height - 4, 26, 36);
}
int NormalizeUiFontScale(int percent) noexcept {
    return percent == 90 || percent == 112 || percent == 125 ? percent : 100;
}
int EffectiveRowHeightDip(int list_row_height, int ui_font_scale) noexcept {
    const int scale = NormalizeUiFontScale(ui_font_scale);
    // 28 DIPs is the compact row that still fits 100% text; grow it with the font.
    const int minimum = scale > 100 ? (28 * scale + 99) / 100 : 0;
    return std::max(list_row_height, minimum);
}

bool ParseAccentRgb(const std::wstring& text, uint32_t& rgb) noexcept {
    const wchar_t* p = text.c_str();
    if (!p || !*p) return false;
    if (*p == L'#') ++p;
    if (wcslen(p) != 6) return false;
    for (int i = 0; i < 6; ++i) {
        if (!iswxdigit(p[i])) return false;
    }
    wchar_t* end = nullptr;
    const unsigned long v = wcstoul(p, &end, 16);
    if (!end || *end != L'\0' || v > 0xFFFFFFul) return false;
    rgb = static_cast<uint32_t>(v);
    return true;
}

void AppPrefs::MigrateIntegration() {
    if (integration_configured) return;
    // Legacy registrations can still own an entry without satisfying the new
    // complete-value checks. Preserve that selected scope for repair.
    const std::wstring exe = integration_residual ? ExePath() : std::wstring();
    const bool folders = open_folders_in_pulse || (integration_residual &&
        HasShellIntegrationOwnership(ShellIntegrationKind::Folders, exe));
    const bool win_e = take_over_win_e || (integration_residual &&
        HasShellIntegrationOwnership(ShellIntegrationKind::WinE, exe));
    const bool this_pc = take_over_this_pc || (integration_residual &&
        HasShellIntegrationOwnership(ShellIntegrationKind::ThisPc, exe));
    const bool recycle_bin = take_over_recycle_bin || (integration_residual &&
        HasShellIntegrationOwnership(ShellIntegrationKind::RecycleBin, exe));
    const bool registered = folders || win_e || this_pc || recycle_bin;
    integration_enabled = registered || take_over_explorer_windows;
    if (registered || take_over_explorer_windows) {
        integration_folders = folders;
        integration_win_e = win_e;
        integration_this_pc = this_pc;
        integration_recycle_bin = recycle_bin;
    }
    integration_configured = true;
}

bool AppPrefs::UpgradeCompatibleFolderOpen() {
    // Restore the direct verb removed by older compatibility mode, preserving
    // explicit scope choices and the normal snapshot/restore mechanism.
    if (!integration_enabled || !integration_folders || !take_over_explorer_windows || open_folders_in_pulse)
        return true;
    const bool applied = ApplyFolderOpen(true, true);
    pulse::diagnostics::runtime::Event("shell_integration_compat_upgrade", {{"success", applied ? 1u : 0u},
        {"folders_active", open_folders_in_pulse ? 1u : 0u}},
        applied ? pulse::diagnostics::runtime::Level::Info : pulse::diagnostics::runtime::Level::Error);
    return applied;
}

bool AppPrefs::Load() {
    const auto load_integration = [this] {
        const auto exe = ExePath();
        take_over_this_pc = ReadThisPcOpen(exe);
        take_over_recycle_bin = ReadRecycleBinOpen(exe);
        integration_residual = ReadIntegrationResidual();
        const bool configured = integration_configured;
        MigrateIntegration();
        const auto reconcile = [&](ShellIntegrationKind kind, bool requested, bool& active) {
            if (!persist || !integration_enabled || !requested || active) return false;
            active = ReconcileLegacyNamespaceOpen(kind, exe);
            const auto failure = LastShellIntegrationFailure();
            if (failure.kind != ShellIntegrationFailureKind::None)
                diagnostics::runtime::TextEvent("shell_integration_failure",
                    {{"item", kind == ShellIntegrationKind::ThisPc ? L"this-pc" : L"recycle-bin"},
                     {"reason", ShellIntegrationFailureName(failure.kind)}, {"value", failure.name}},
                    {{"startup", 1}, {"requested", 1}, {"status", static_cast<uint64_t>(failure.status)}},
                    diagnostics::runtime::Level::Error);
            return active;
        };
        const bool pc_repaired = reconcile(ShellIntegrationKind::ThisPc, integration_this_pc, take_over_this_pc);
        const bool bin_repaired = reconcile(ShellIntegrationKind::RecycleBin, integration_recycle_bin, take_over_recycle_bin);
        if (pc_repaired || bin_repaired) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        integration_incomplete = ReadIntegrationIncomplete();
        integration_other_exe = ReadIntegrationOtherExe();
        if (persist) diagnostics::runtime::Event("shell_integration_load", {
            {"configured", configured}, {"integration", integration_enabled},
            {"this_pc", integration_this_pc}, {"this_pc_active", take_over_this_pc}, {"this_pc_repaired", pc_repaired},
            {"recycle_bin", integration_recycle_bin}, {"recycle_bin_active", take_over_recycle_bin},
            {"recycle_bin_repaired", bin_repaired}});
    };
    if (persist && HasLegacyShellIntegrationResidue()) {
        const bool repaired = RepairLegacyShellIntegrationResidue();
        pulse::diagnostics::runtime::Event("shell_integration_legacy_repair", {{"success", repaired ? 1u : 0u}});
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    const std::wstring dir = GetPulseDataDir();
    loaded_data_dir = dir;
    if (dir.empty()) {
        launch_on_startup = ReadLaunchOnStartup();
        open_folders_in_pulse = ReadFolderOpen();
        take_over_win_e = ReadWinE();
        load_integration();
        if (persist && integration_enabled && integration_folders && open_folders_in_pulse &&
            ReconcileFolderExploreOnce(ExePath()))
            SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        return false;
    }
    std::wstring json;
    const std::wstring file = dir + L"\\app.json";
    const DWORD attributes = GetFileAttributesW(file.c_str());
    const DWORD attribute_error = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    const bool missing = attributes == INVALID_FILE_ATTRIBUTES &&
        (attribute_error == ERROR_FILE_NOT_FOUND || attribute_error == ERROR_PATH_NOT_FOUND);
    if (!missing && (!ReadUtf8File(file, json) || !FromJson(json))) {
        load_failed = true;
        return false;
    }
    load_failed = false;
    had_file = !missing;
    if (missing && persist) {
        const std::wstring exe = ExePath();
        const auto slash = exe.find_last_of(L"\\/");
        // Profiles that already have an app.json keep what they read.
        ApplyFirstRunLayout(slash != std::wstring::npos ? exe.substr(0, slash + 1) + L"setup-defaults.ini" : std::wstring());
    }
    if (persist) {
        const auto exe = ExePath();
        MigrateLegacyWinECommand(exe);
        bool changed = false;
        if (MigrateDriveExplore(exe, !integration_configured || (integration_enabled && integration_folders),
                              changed) && changed)
            SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    launch_on_startup = ReadLaunchOnStartup();
    open_folders_in_pulse = ReadFolderOpen();
    take_over_win_e = ReadWinE();
    // Older builds registered the Run command without --startup.
    if (persist && launch_on_startup && StartupCommandNeedsRepair(ReadRunCommand(), ExePath()))
        ApplyLaunchOnStartup(true);
    load_integration();
    // Only historical compatibility mode removed the direct verb. A normal
    // observer preference must never trigger a registry repair on startup.
    if (pulse::json::ExtractBool(json, L"integration_folders_compat", false))
        UpgradeCompatibleFolderOpen();
    if (persist && integration_enabled && integration_folders && open_folders_in_pulse &&
        ReconcileFolderExploreOnce(ExePath()))
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return true;
}

void AppPrefs::ApplyFirstRunLayout(const std::wstring& ini_path) {
    if (ini_path.empty() || !ApplySetupDefaults(ini_path)) ui_mode = L"standard";
    ApplyUiPreset(*this, ui_mode);
}

bool AppPrefs::ApplySetupDefaults(const std::wstring& ini_path) {
    const wchar_t* ini = ini_path.c_str();
    global_search_enabled = GetPrivateProfileIntW(L"features", L"global_search", global_search_enabled ? 1 : 0, ini) != 0;
    wchar_t value[32]{};
    GetPrivateProfileStringW(L"ui", L"mode", L"", value, 32, ini);
    const bool has_mode = IsUiModeId(value);
    if (has_mode) ui_mode = value;
    GetPrivateProfileStringW(L"ui", L"theme", L"", value, 32, ini);
    if (std::wstring_view theme(value); theme == L"light") theme_mode = 1;
    else if (theme == L"dark") theme_mode = 2;
    // "system" keeps -1: a fresh profile has no legacy session theme, so it follows Windows.
    GetPrivateProfileStringW(L"ui", L"accent", L"", value, 32, ini);
    uint32_t rgb = 0;
    if (value[0] && ParseAccentRgb(value, rgb)) {
        wchar_t hex[8]{};
        swprintf_s(hex, L"%06X", rgb);
        accent_rgb = hex;
        accent_follow_system = false;
    }
    return has_mode;
}

namespace {
bool PickerKeyMatches(const std::wstring& line, std::wstring_view key) {
    return line.size() > key.size() + 1 && line[key.size()] == L'|' &&
        std::wstring_view(line).substr(0, key.size()) == key;
}
} // namespace

std::wstring AppPrefs::PickerFolder(std::wstring_view key) const {
    if (key.empty()) return {};
    for (const auto& line : picker_folders)
        if (PickerKeyMatches(line, key)) return line.substr(key.size() + 1);
    return {};
}

bool AppPrefs::RememberPickerFolder(std::wstring_view key, const std::wstring& folder) {
    if (key.empty() || folder.empty() || key.find(L'|') != std::wstring_view::npos ||
        folder.find_first_of(L"|\r\n") != std::wstring::npos)
        return false;
    std::wstring line(key);
    line += L'|';
    line += folder;
    if (!picker_folders.empty() && picker_folders.front() == line) return false;
    std::erase_if(picker_folders, [&](const std::wstring& item) { return PickerKeyMatches(item, key); });
    picker_folders.insert(picker_folders.begin(), std::move(line));
    if (picker_folders.size() > kPickerFolderLimit) picker_folders.resize(kPickerFolderLimit);
    return true;
}

bool AppPrefs::Save() const {
    if (!persist) return true;
    if (load_failed) return false;
    const std::wstring dir = GetPulseDataDir();
    if (dir.empty()) return false;
    GlobalAsyncFileWriter().Flush();
    return WriteUtf8FileAtomic(dir + L"\\app.json", ToJson());
}

bool AppPrefs::SaveAsync() const {
    if (!persist) return true;
    if (load_failed) return false;
    const std::wstring dir = loaded_data_dir.empty() ? GetPulseDataDir() : loaded_data_dir;
    if (dir.empty()) return false;
    return GlobalAsyncFileWriter().Submit(dir + L"\\app.json", ToJson());
}

} // namespace pulse::app
