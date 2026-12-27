// app_prefs.h — General app settings (startup, close-to-tray).
#pragma once
#include "../ui/window_glass_settings.h"
#include "folder_view_prefs.h"
#include "folder_sort_prefs.h"
#include "entry_group.h"
#include "../ui/details_column_set.h"
#include "media_column_prefs.h"
#include "toolbar_selection.h"
#include "toolbar_tools.h"
#include "toolbar_view_order.h"
#include "title_buttons.h"
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::app {

// Remembered folder-picker entry points (AppPrefs::picker_folders).
inline constexpr size_t kPickerFolderLimit = 32;

struct AppPrefs {
    bool persist = true;
    bool launch_on_startup = false;
    bool keep_running_on_close = false;
    // notify_icon_mode: the notification-area icon while closing keeps Pulse
    // running: 0 always, 1 only while the window is closed to it, 2 never
    // (a second launch brings the window back; #57).
    int notify_icon_mode = 0;
    bool open_folders_in_pulse = false;
    int open_pulse_icon = 0;
    int open_this_pc = 0;
    int open_win_e = 0;
    int new_window_shows = 2;
    bool arrange_include_minimized = false;
    int arrange_gap = 0;
    bool take_over_win_e = false;
    bool take_over_this_pc = false; // HKCU This PC open verb (default_file_manager.h)
    bool take_over_recycle_bin = false; // HKCU Recycle Bin open verb (default_file_manager.h)
    bool integration_enabled = false;
    bool integration_folders = true;
    bool integration_win_e = true;
    bool integration_this_pc = true;
    // New installs take the Recycle Bin over with the rest; preferences saved
    // before it existed keep it unselected (no false "changed" warning).
    bool integration_recycle_bin = true;
    bool integration_configured = false; // runtime: new-format preferences were loaded
    bool integration_residual = false; // runtime: some association still belongs to Pulse
    bool integration_incomplete = false;
    std::wstring integration_other_exe; // runtime: another Pulse copy owns the associations
    bool take_over_explorer_windows = false; // supplemental Explorer observer while integration is enabled
    bool shell_tag_menu = false;    // File Explorer "Pulse tags" submenu (shell_tag_menu.cpp syncs HKCU)   // registry is the source of truth (not in app.json)
    bool verify_copies = false;
    bool show_status_performance = false;
    bool show_pinned_tab_names = true;
    // Details list presentation.
    bool list_smart_date = true;
    bool list_zebra_rows = true;
    bool list_tree_sticky = true;      // 滚动时固定上级: details tree folders stay pinned
    bool list_scroll_past_end = true;  // 滚动到最后一项之后: lists scroll on past their end (room to drop)
    bool list_size_bar = false;
    // Folders in the list get their size worked out on their own; off, the
    // size cell offers it per folder (a size sort still asks for them all).
    bool folder_size_auto = true;
    bool photo_wall_auto = false;     // default only, never override a saved folder view
    bool photo_wall_hint = true;      // suggest the photo wall in photo folders (once per folder)
    bool list_tag_name_color = false; // tint tagged names with their first tag's color
    bool list_selection_outline = false; // accent outline around selected items (#78)
    // Grid thumbnails: default-program badge, plus playing time on videos.
    bool list_thumbnail_badges = true;
    bool folder_card_style = false;   // icon grids: folders as cards (cover picture or tint)
    int folder_card_preset = 0;       // 卡片封面: 0 mix, 1..7 silver champagne violet crimson jade mist plum
    bool folder_card_photos = true;   // a folder's first picture is its cover
    bool folder_card_tags = true;     // tagged folders take their first tag's colour
    bool folder_card_fan = true;      // pages fan out of a hovered card
    int folder_card_glass = 55;       // 玻璃: how frosted the front flap is, 0 clear .. 100 frosted
    MediaViews media_views;
    bool media_columns = true;          // 媒体文件夹使用专用列 (media_columns_ui.h)
    // 修改时间提示 (ui/mtime_hint.h): 0 off, 1 dots, 2 bars, 3 text only.
    int list_mtime_hint = 1;
    int list_mtime_range = 7;         // days: 1, 3, 7, 30
    int list_mtime_palette = 0;       // 0 accent, then 冷暖 / 青碧 / 琥珀 / 极光 / 石墨
    bool list_mtime_fade = true;
    bool list_mtime_tree = true;      // folders follow change tracking's newest change inside
    bool list_mtime_other_views = true;
    // 图标视图: a folder's size (or —, not counted yet) on the line under its name.
    bool list_icon_folder_size = true;
    bool list_mtime_bold = true;
    bool list_mtime_flash = true;
    // 鼠标与选择: single-click opens items (0 = double-click), the name band
    // that hints it (0 on hover, 1 always), hover selection, item check boxes.
    bool single_click_open = false;
    int double_click_interval_ms = 0; // 0 follows Windows; custom file-click interval in ms.
    int name_highlight = 0;
    bool hover_select = false;
    bool item_checkboxes = false;
    // 同步状态: OneDrive placeholders and SVN working copies.
    bool sync_onedrive = true;
    bool sync_svn = true;
    bool git_plain_terms = true;     // Git UI: plain wording by default (vs Git terms)
    int tab_active_style = 0; // 0: C soft lift, 1: B gradient fill
    int tab_layout = 0;
    int tab_max_rows = 3;
    bool tab_overflow_list = false;   // with tab_layout 0: 收进列表 — one row, the rest in the 「⧉ N」 list
    bool vertical_tabs = false;       // tabs as the first sidebar section
    // Staging tray folds away while empty (drags still show it). Sidebar v3:
    // hidden for new profiles; an app.json without the key keeps the old strip.
    bool tray_hide_when_empty = true;
    // Floating staging shelf (Dropshelf fusion):
    bool shelf_shake_enabled = true;   // shake mouse while dragging to summon shelf
    int shelf_shake_sensitivity = 1;   // 0 low, 1 medium, 2 high
    int shelf_summon_pos = 0;          // 0 near pointer, 1 last position, 2 right screen edge
    bool shelf_auto_hide = true;       // auto-hide 1.5s after last item leaves (unless pinned)
    bool shelf_has_last_pos = false;
    int shelf_last_x = 0;              // screen pixels
    int shelf_last_y = 0;
    bool shelf_pinned = false;
    bool shelf_view_grid = true;
    // 网络位置 (Settings → 文件操作): machine-local, not in settings export.
    bool lan_discovery = true;           // look for LAN devices when the network page opens
    bool network_recent_enabled = true;  // remember and list 最近访问
    bool recent_items_enabled = true;    // record opened files and visited folders
    bool show_hidden_shares = false;     // list C$ / ADMIN$ in a server's shares
    int lan_cache_mode = 0;              // keep found devices: 0 10 min, 1 1 h, 2 this session
    bool sidebar_collapsed = false;   // sidebar folded to its icon rail (Ctrl+B)
    bool favorites_bar = false;       // 收藏栏 under the command row (Ctrl+Shift+B)
    bool favorites_bar_icon_only = false;
    // 0 folders first, 1 folders last, 2 mixed with files
    int folder_sort_mode = 0;
    // Optional Details columns for every folder (ui/details_column_set.h bits).
    uint32_t details_columns = ui::kDetailsColumnsDefault;
    // Their left-to-right order, dragged in the column header.
    ui::DetailsColumnOrder details_column_order = ui::kDetailsColumnOrderDefault;
    // Where Pulse opens. home_folder is the default location; empty means This PC.
    // startup_open: 0 restore the last tabs, 1 open the default location.
    // new_tab_open: 0 the current folder, 1 the default location.
    int startup_open = 0;
    int new_tab_open = 0;
    // external_open: where a folder opened from another program goes
    // (multi-window M7, plan §6): 0 smart, 1 always a tab, 2 always a new window.
    int external_open = 0;
    // Closing the only tab closes the window (app/last_tab_close.h). New installs
    // follow File Explorer (Ctrl+W on the only tab closes the window); a saved file
    // without the key predates the setting and keeps the window (see FromJson).
    bool close_window_with_last_tab = true;
    // Double-clicking a tab closes it, like its close button (app/last_tab_close.h).
    bool close_tab_on_double_click = false;
    // A plain click on a sidebar row (收藏, 快速访问, 磁盘, 网络, 云盘, 标签,
    // 工作区, 已保存的搜索) opens it in a new tab; a tab already on that
    // location is reused. Ctrl+click and the middle button always do.
    bool sidebar_new_tab = false;
    bool dim_inactive_panes = true;   // 分屏时淡化非活动窗格
    // Settings > 右键菜单: 0 original compact strip, 1 wide labelled buttons,
    // 2 narrow labelled buttons (three-way segmented choice).
    int context_menu_icon_style = 0;
    bool confirm_recycle_delete = false; // ask before Delete moves items to the Recycle Bin
    // Sign-in launches (Run value with --startup) stay hidden behind the tray icon.
    bool start_in_tray = false;
    std::wstring home_folder;
    // Text rendering: 0 auto (LumaText), 1 sharp (pixel-snapped DirectWrite), 2 smooth
    int text_render = 0;
    // Interface font size in percent of the built-in sizes: 90 / 100 / 112 / 125.
    int ui_font_scale = 100;
    FolderViewPrefs folder_views;
    FolderSortPrefs folder_sorts;
    FolderGroupPrefs folder_groups;
    bool search_pinyin = true;
    bool global_search_enabled = false;
    // Search master switch: index service, search box, global and content search.
    // Off leaves only the folder filter; the service exits at start until it is on.
    bool search_enabled = true;
    uint32_t global_search_modifiers = 1; // MOD_ALT
    uint32_t global_search_key = 32; // VK_SPACE
    // Quick search popup size in DIP after the user resized it; 0 = default.
    int global_search_width = 0;
    int global_search_height = 0;
    bool global_search_positioned = false;
    int global_search_x = 0, global_search_y = 0;
    // Two clean Ctrl taps summon the quick search popup too (with global search on).
    bool global_search_double_ctrl = true;
    int global_search_double_ctrl_ms = 300; // longest gap between the taps: 200 / 300 / 400
    bool dialog_jump_bar = true;             // jump bar under other programs' Open / Save dialogs
    bool dialog_jump_auto = false;           // a new dialog goes to the current Pulse folder once
    bool jump_history = true;                // frequent places first (jump_history.tsv)
    bool dialog_adaptive_legacy = true;      // non-elevated adaptive legacy Win32/WinForms/WinUI dialog takeover
    bool global_search_apps = true;          // Start menu programs in quick search results
    bool global_search_apps_first = false;   // 应用 group above 跳转 / 最佳匹配
    // Quick search order (global_search_arrange.h values): sort, direction,
    // folder placement and grouping, kept between summons.
    int global_search_sort = 0;
    bool global_search_sort_desc = false;
    int global_search_folders = 0;
    int global_search_group = 0;
    bool show_hidden_files = false;
    // 文件扩展名 (a toolbar switch): off draws files of a registered type
    // without their extension, as File Explorer can (ui/known_extensions.h).
    bool show_file_extensions = true;
    // Hidden + system attributes; File Explorer keeps these behind a separate option.
    bool show_protected_os_files = false;
    // Double click on empty list space: 0 nothing, 1 back, 2 up (blank_pane_click.h).
    int blank_click_action = 0;
    // Quick look trigger (Settings > 快速预览): 0 a card appears after the
    // pointer rests on a file (hover_preview_delay_ms), Space still opens the
    // full preview; 1 only Space previews. See kPreviewTrigger*.
    int preview_trigger = 0;
    int hover_preview_delay_ms = 500; // 300 / 500 / 800
    // The card's size step: 0 small, 1 medium, 2 large (kHoverCardSize*). The
    // card takes the content's shape within it; Ctrl enlarges it while held.
    int hover_card_size = 1;
    // The Quick Look window (Settings > 快速预览 > 预览窗口, kPreviewSize*):
    // 0 fits the picture or video, 1 standard, 2 large, 3 maximized, 4 full
    // screen. Its title bar switches this too.
    int preview_size = 0;
    // A size the user dragged the window to (screen pixels; width 0 = none)
    // is used instead of preview_size while preview_remember_size is on.
    bool preview_remember_size = true;
    int preview_rect_x = 0, preview_rect_y = 0, preview_rect_w = 0, preview_rect_h = 0;
    // Space on a video or animation: true closes the preview as on every
    // other file (K pauses); false plays / pauses.
    bool preview_space_closes = true;
    // System-wide Spacebar Quick Look in Explorer, Desktop, Open/Save dialogs, and Everything.
    bool global_quick_look_space = true;
    // kPreviewLoop*: 0 animations loop and videos stop at the end, 1 both
    // loop, 2 neither (an animation plays as often as its file says).
    int preview_loop = 0;
    // Holding the left button on a file previews it until released: 0 off,
    // else the delay in ms (300 / 500 / 800).
    int hold_preview_ms = 0;
    // How many more times a video shows the "Space closes" key hint.
    int preview_key_hint_left = 3;
    bool preview_prefer_system = false; // Office previews with a native/system switch
    int preview_volume_percent = 100;
    bool preview_muted = false;
    bool preview_immersive = true;   // Quick Look photo viewer for pictures / videos
    bool preview_filmstrip_collapsed = false;   // photo viewer: filmstrip folded to a handle (H)
    bool change_tracking_enabled = false;
    int change_tracking_days = 7;
    // system / zh-CN / en-US
    int theme_mode = -1; // legacy session theme, or 0 system / 1 light / 2 dark
    // Interface layout (ui_modes_mockup): "zen" 专注 / "standard" 标准 / "pro" 工作台.
    // Installs from the new setup start at its pick (标准 by default) with that
    // preset applied; everything else - profiles saved before the key existed,
    // portable and test profiles - reads as pro, the interface they already have.
    std::wstring ui_mode = L"pro";
    // Window-structure options of the layouts (ui_layout.h); defaults are the
    // 工作台 values, i.e. Pulse as it was before the modes.
    int ui_sidebar_mode = 0;          // 0 docked, 1 floating (edge hover), 2 hidden
    int ui_sidebar_side = 0;          // 侧边栏位置: 0 left, 1 right (the panes and details move left of it)
    bool ui_sidebar_full = false;     // 侧边栏通顶: a docked sidebar runs up to the title bar, the rows beside it
    bool ui_address_title = false;    // 标题式地址栏: address in the title bar as a large folder title over small crumbs
    bool ui_panel_cards = false;      // 面板做成卡片: over a wallpaper the sidebar, address row, panes and details float apart
    int ui_details_dock = 0;          // 详情窗格位置: 0 right, 1 bottom (preview left, info right)
    int details_bottom_height = 240;  // the bottom dock's height (DIP), dragged at its top edge
    int ui_extension_dock = 0;        // 扩展面板位置: 0 right of the panes, 1 under them
    bool ui_sidebar_lite = false;     // only quick access, starred, cloud and drives
    bool ui_show_tabs = true;         // off: the title shows the current tab and a tab list
    bool ui_address_in_title = false; // the address row moves into the title bar
    int ui_command_mode = 0;          // 0 full command row, 1 a few commands in the address row, 2 none
    int ui_command_dock = 0;          // 命令栏位置 (full row only): 0 under the address row, 1 above the status bar
    bool ui_toolbar_labels = true;
    // 设置 › 外观 ›「显示产品图标」: off hides the app icon, the letter mark and
    // the Pulse name in the title bar, so the tabs start at the far left.
    bool ui_show_title_brand = true;
    bool ui_status_bar = true;
    bool ui_selection_float = false;  // selection quick actions float at the bottom
    // 圆角: DIP added to the corner radii (0, 4, 8, 12; 专注 4). Saved as ui_radius
    // and, for an older Pulse, as ui_rounded (any extra = its larger corners).
    int ui_radius = 0;
    std::wstring ui_title_buttons = L"win,layout,settings,|,theme,-ai"; // title_buttons.h
    std::wstring ui_status_items = L"ai,count,git,sel,undo"; // status_items.h
    // 主题包: the chosen theme as "package.id/theme.id" (manifest contributes.themes);
    // empty for Pulse's own colors. A theme whose package is gone or disabled is ignored.
    std::wstring ui_theme;
    // 主题弹窗 › 微调 › 强调色 over a theme pack's own accent ("RRGGBB", empty = the
    // pack's). Cleared when another theme is chosen.
    std::wstring ui_theme_accent;
    // 图标主题包: the chosen icon theme as "package.id/icon-theme.id" (manifest contributes.iconThemes);
    // empty for system/Pulse default icons.
    std::wstring ui_icon_theme;
    // 主题弹窗 › 组合 › 命令图标: whose command icons (双色 / 线宽 / 分类色) are drawn —
    // "" the colours' pack, "pulse" Pulse's own, else a theme key "package/theme".
    std::wstring ui_command_icons;
    // 主题弹窗 › 微调 (theme_look.h): 对比度 0 柔和 / 1 标准 / 2 高; 选中样式 0 色条 /
    // 1 填充 / 2 描边; 标签页 0 卡片 / 1 下划线 / 2 胶囊; 图标 1 双色 / 0 单色 and the
    // line width in hundredths of a DIP (125..225, step 25). -1 everywhere = the theme
    // pack's appearance, else Pulse's standard look; choosing a pack resets them.
    int ui_contrast = -1;
    int ui_selection_style = -1;
    int ui_tab_style = -1;
    int ui_icon_two_tone = -1;
    int ui_icon_stroke = -1;
    // What the layout is based on beside a starting point (layout_sources.h):
    // "" = ui_mode's preset, "pack:<package>/<layout>" a theme pack's layout,
    // "saved:<n>" one of ui_saved_layouts. 恢复 and "改了 n 项" measure from it.
    std::wstring ui_layout_source;
    // 存当前: saved layouts, each a 界面方案 profile with a "name" (at most 8).
    std::vector<std::wstring> ui_saved_layouts;
    std::wstring language = L"system";
    // none / acrylic-material / mica / mica-alt  (legacy dwm-blur → acrylic)
    ui::WindowGlassSettings window_glass;
    std::wstring window_effect = L"mica-alt";
    // Menus blur the window under them (WinUI in-app acrylic); see FluentMenu.
    bool menu_acrylic = true;
    std::wstring background_image;
    // Interface transparency 0..90 (json panel_transparency). 25/50/75 match the
    // former subtle/balanced/vivid levels; applies to image, Acrylic and Mica.
    int wallpaper_look = 50;
    int wallpaper_blur = 14; // wallpaper blur in DIPs 0..40 (json wallpaper_blur_px)
    // 侧边栏与标题栏 0..100 under Acrylic / Mica (json frame_transparency):
    // 0 solid, 10 the look from before the setting, 100 the material itself.
    int frame_transparency = 10;
    int row_height = 34; // file-list row height in DIPs (24..48)
    int sidebar_width = 224; // DIPs
    int ui_search_width = 0; // 搜索框宽度 in DIPs (140..360); 0 = 自动, follows the window
    int ui_spacing = 4; // 间距: the gap around and between the panes, DIPs (0..8)
    int ui_bar_height = 44; // 工具栏行高: the address and command rows, DIPs (36..52)
    bool address_search_current = false;
    bool address_search_content = false;
    // Unscoped content searches (content_scope_mode.h): 0 not chosen yet, which
    // searches the user folders and asks once; 1 Desktop/Documents/Downloads;
    // 2 all drives.
    int content_scope = 0;
    int tray_icon_size = 48; // staging-tray deck icon edge in DIPs (32..64)
    // Interaction hints: status-bar context hints + one-time teaching tips.
    bool show_hints = true;
    bool status_hints_learned = false; // Retire status-bar onboarding after a file operation.
    // Background update checks and their "update available" toasts (Settings > About).
    bool auto_check_updates = true;
    uint32_t tips_seen = 0; // bit per app::TeachTip already shown or dismissed
    // 自定义工具栏 (toolbar redesign note 5): the New button's main part makes
    // 0 a folder, 1 the type made last (toolbar_last_new: 0 folder, 1 text
    // document), 2 nothing: the whole button opens the New menu.
    int toolbar_new_primary = 0;
    int toolbar_last_new = 0;
    // Tools pinned to the toolbar, in toolbar order, by id (toolbar_tools.h).
    // Saved as json toolbar_tools (+ toolbar_tools_v); older prefs had the
    // toolbar_pins mask. A fresh install gets the prototype's default.
    std::vector<std::wstring> toolbar_tools = DefaultToolbarTools();
    // The command row's other two drop zones (toolbar_tools.h): ids of the pins
    // that sit left of 排序/筛选/分组 or right of them. A pin in neither is in
    // the default zone, right of 新建. Saved as json toolbar_view_left_tools /
    // toolbar_view_right_tools; the legacy ::right marker moves into the left
    // list when a preferences file is read.
    std::vector<std::wstring> toolbar_view_left_tools;
    std::vector<std::wstring> toolbar_view_right_tools;
    // Plugin commands already pinned once for PULSE_COMMAND_TOOLBAR ("native:<pkg>:<cmd>"):
    // a command the user unpinned is not pinned again.
    std::vector<std::wstring> toolbar_suggested;
    // 排序 / 筛选 / 分组 at the toolbar's right (自定义工具栏 → 排序与筛选).
    // An active filter or grouping shows its control even when hidden.
    bool toolbar_show_sort = true;
    bool toolbar_show_filter = true;
    bool toolbar_show_group = true;
    std::vector<std::wstring> toolbar_view_order = NormalizeToolbarViewOrder({});
    // Actions the selection chip may show, in chip order, by id
    // (toolbar_selection.h). Without the json key: all, default order.
    std::vector<std::wstring> toolbar_selection = DefaultToolbarSelection();
    // How many of them the chip shows; the rest stay in its More menu.
    int selection_chip_cap = kSelectionChipCapDefault;
    // Programs pinned to the toolbar (自定义工具栏 → 固定的软件), in toolbar
    // order: .exe paths or shortcuts to them, at most app::kMaxToolbarApps.
    std::vector<std::wstring> toolbar_apps;
    // Pinned apps followed by a separator (paths from toolbar_apps); the
    // separator moves with its app and goes when the app is unpinned.
    std::vector<std::wstring> toolbar_app_breaks;
    // Empty = theme default, or Windows when explicitly selected.
    std::wstring accent_rgb;
    bool accent_follow_system = false;
    // Tag colors the user added via the custom color dialog (0xRRGGBB),
    // appended after the seven Finder defaults in the swatch strip.
    std::vector<uint32_t> custom_tag_colors;
    // Tag ids the tag panel lists under 最近用过, newest first (at most 5).
    std::vector<std::wstring> recent_tags;
    // Home order followed by the most recent numeric setting changes.
    std::vector<std::wstring> settings_discovery;
    // Extension package ids whose generated files publish without asking each time.
    std::vector<std::wstring> extension_publish_trusted;
    // Extension columns and icon badges (pulse.columns) the user hid in the
    // column menu, as "<package>/<id>"; and the widths dragged for columns,
    // as "<package>/<id>|<dip>".
    std::vector<std::wstring> extension_columns_hidden;
    std::vector<std::wstring> extension_column_widths;
    // Pulse's folder picker, per entry point (#58-9): one "key|folder" line
    // each, newest first, so the tray, duplicate scan, quick access... each
    // open where they were last used instead of overwriting one another.
    std::vector<std::wstring> picker_folders;
    // Settings > 快捷键: one "Id=Ctrl+Shift+C|F8" line per changed action
    // (app/keymap.h); defaults are not stored.
    std::vector<std::wstring> shortcuts;
    int duplicate_scan_scope = 0; // 0 folder, 1 drive, 2 all local disks
    std::wstring duplicate_scan_folder;
    std::wstring duplicate_scan_drive;
    // Version that last ran with these prefs; drives the one-time "updated" toast.
    std::wstring last_seen_version;
    std::wstring tray_dests; // staging tray: recent drop folders, newest first, '|'-joined (max 3)
    bool had_file = false; // runtime only: app.json existed when Load() ran
    std::wstring loaded_data_dir; // runtime only: avoid shell/directory probes on interactive async saves
    bool load_failed = false; // blocks saving defaults over an unreadable/damaged existing file

    void ResetToDefaults();
    bool Load();
    // First run only (no app.json): adopt the installer's setup-defaults.ini choices,
    // [features] global_search and [ui] mode / theme / accent. Missing keys keep defaults.
    // Returns whether [ui] named a layout (the caller then applies its preset).
    bool ApplySetupDefaults(const std::wstring& ini_path);
    // A profile with no app.json: the installer's layout preset, else 标准 (the two bands).
    // An empty path means there is no installer ini to read.
    void ApplyFirstRunLayout(const std::wstring& ini_path);
    bool Save() const;
    bool SaveAsync() const;
    std::wstring ToJson() const;
    bool FromJson(const std::wstring& json);
    // The folder last picked from `key`; empty when none is remembered.
    std::wstring PickerFolder(std::wstring_view key) const;
    // Remembers `folder` for `key`; true when picker_folders changed.
    bool RememberPickerFolder(std::wstring_view key, const std::wstring& folder);
    void MigrateIntegration();
    bool UpgradeCompatibleFolderOpen();
    bool ReadIntegrationResidual() const;
    bool ReadIntegrationIncomplete() const;
    std::wstring ReadIntegrationOtherExe() const;

    // HKCU Run key is the source of truth; call after Load() and on toggle.
    bool ReadLaunchOnStartup() const;
    bool ApplyLaunchOnStartup(bool on);

    // HKCU Directory/Drive open verbs; call after Load() and on toggle.
    bool ReadFolderOpen() const;
    bool ApplyFolderOpen(bool on, bool compatibility_upgrade = false);

    // HKCU "File Explorer" launch verb used by Win+E and the taskbar Explorer
    // pin ({52205fd8-...}\shell\opennewwindow). Original values are kept by
    // shell_integration_registry and restored only while Pulse still owns them.
    bool ReadWinE() const;
    bool ApplyWinE(bool on);

    bool StoreBackgroundImage(const std::wstring& source_path);
    void ClearBackgroundImage();

    // Closing the last window hides it to the tray instead of exiting. Only
    // "keep running after close" decides this: features that need a running
    // Pulse (global search, Explorer window takeover) work while it runs and
    // stop with it, so turning the switch off really ends Pulse on close.
    bool KeepsRunningInBackground() const {
        return keep_running_on_close;
    }
};

constexpr int kPreviewTriggerHover = 0;
constexpr int kPreviewTriggerSpace = 1;
inline int NormalizePreviewTrigger(int value) noexcept {
    return value == kPreviewTriggerSpace ? kPreviewTriggerSpace : kPreviewTriggerHover;
}
inline int NormalizeDoubleClickInterval(int ms) noexcept {
    return ms == 0 ? 0 : std::clamp(ms, 200, 1000);
}

inline int NormalizeHoverPreviewDelay(int ms) noexcept {
    return ms == 300 || ms == 800 ? ms : 500;
}
constexpr int kHoverCardSmall = 0;
constexpr int kHoverCardMedium = 1;
constexpr int kHoverCardLarge = 2;
constexpr int kHoverCardXLarge = 3;
inline int NormalizeHoverCardSize(int value) noexcept {
    return value == kHoverCardSmall || value == kHoverCardLarge || value == kHoverCardXLarge
        ? value : kHoverCardMedium;
}
constexpr int kPreviewSizeFit = 0;
constexpr int kPreviewSizeStandard = 1;
constexpr int kPreviewSizeLarge = 2;
constexpr int kPreviewSizeMaximized = 3;
constexpr int kPreviewSizeFullScreen = 4;
inline int NormalizePreviewSize(int value) noexcept {
    return value >= kPreviewSizeFit && value <= kPreviewSizeFullScreen ? value : kPreviewSizeFit;
}
constexpr int kPreviewLoopAnimations = 0;
constexpr int kPreviewLoopAll = 1;
constexpr int kPreviewLoopNone = 2;
inline int NormalizePreviewLoop(int value) noexcept {
    return value == kPreviewLoopAll || value == kPreviewLoopNone ? value : kPreviewLoopAnimations;
}
inline int NormalizeHoldPreview(int ms) noexcept {
    return ms == 300 || ms == 500 || ms == 800 ? ms : 0;
}

std::wstring FolderOpenCommandLine(const std::wstring& exe);
bool FolderOpenCommandIsOurs(const std::wstring& command, const std::wstring& exe);
bool ParseAccentRgb(const std::wstring& text, uint32_t& rgb) noexcept;
// Menu row height for a file-list row height: 2 DIPs taller, kept within
// 28..40, so 紧凑/标准/宽松 (28/34/40) give 30/36/40 (#27).
int MenuRowHeightDip(int list_row_height) noexcept;
// Interface font size: only 90/100/112/125 are kept, anything else is 100.
int NormalizeUiFontScale(int percent) noexcept;
// List row height actually used: the chosen density, raised so larger
// interface fonts still fit (112% -> at least 32, 125% -> at least 35).
int EffectiveRowHeightDip(int list_row_height, int ui_font_scale) noexcept;

} // namespace pulse::app
