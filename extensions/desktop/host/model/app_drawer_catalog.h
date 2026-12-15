// app_drawer_catalog.h - Pure C++20 Android-style App Drawer catalog model:
// smart auto-categorizer, Chinese Pinyin-initial & A-Z index engine, 5 sort modes,
// 3 view modes, custom categories / pin / hide / usage tracking, and atomic JSON state.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pulse::desktop::model {

// ---------------------------------------------------------------------------
// Category ID & Alpha Constants
// ---------------------------------------------------------------------------

// Virtual filter IDs used by CategoryTabs mode.
inline constexpr std::string_view kAppCatAll    = "all";
inline constexpr std::string_view kAppCatPinned = "pinned";

// Built-in category IDs (9 categories, ordered by display priority).
inline constexpr std::string_view kAppCatSystem  = "builtin:system";
inline constexpr std::string_view kAppCatOffice  = "builtin:office";
inline constexpr std::string_view kAppCatDev     = "builtin:dev";
inline constexpr std::string_view kAppCatSocial  = "builtin:social";
inline constexpr std::string_view kAppCatMedia   = "builtin:media";
inline constexpr std::string_view kAppCatDesign  = "builtin:design";
inline constexpr std::string_view kAppCatBrowser = "builtin:browser";
inline constexpr std::string_view kAppCatGames   = "builtin:games";
inline constexpr std::string_view kAppCatOther   = "builtin:other";

// Prefix for user-created custom category IDs ("custom:<N>").
inline constexpr std::string_view kAppCustomCategoryPrefix = "custom:";

// Special alpha-rail key for the pinned section ("★").
inline constexpr wchar_t kAppAlphaPinned = L'\x2605';

// ---------------------------------------------------------------------------
// Core Enums & Data Structures (locked contract from #115 Section 4)
// ---------------------------------------------------------------------------

enum class AppDrawerSortMode : uint8_t {
    Smart = 0,
    NameAsc = 1,
    NameDesc = 2,
    RecentUsed = 3,
    RecentInstalled = 4,
};

enum class AppDrawerViewMode : uint8_t {
    CategoryTabs = 0,
    GroupedByCat = 1,
    GroupedByAlpha = 2,
};

struct AppDrawerRawItem {
    std::wstring app_id;            // canonical lowercase key (aumid or resolved exe path)
    std::wstring display_name;
    std::wstring launch_uri;        // "shell:AppsFolder\\<id>" or .exe/.lnk
    std::wstring aumid;
    std::wstring target_path;       // resolved Win32 .exe (empty for pure UWP)
    std::wstring shortcut_path;     // optional Start Menu .lnk
    std::wstring start_menu_folder; // relative Start Menu subfolder hint
    int64_t installed_utc = 0;      // Unix seconds (shortcut/exe mtime)
    bool is_uwp = false;
};

struct AppDrawerItem {
    AppDrawerRawItem raw;
    std::string auto_category_id;
    std::string category_id;        // manual override (if valid) else auto_category_id
    bool has_manual_category = false;
    bool pinned = false;
    bool hidden = false;
    uint32_t launch_count = 0;
    int64_t last_launched_utc = 0;
    wchar_t alpha_bucket = L'#';    // L'A'..L'Z' or L'#' (Pinyin-initial aware)
    std::wstring pinyin_initials;   // lowercase ASCII initials (e.g. L"wx", L"blbl", L"vsc")
};

struct AppDrawerCategory {
    std::string id;
    std::wstring name;
    wchar_t glyph = L'\xE8EC';
    bool builtin = false;
    int sort_order = 0;
};

struct AppDrawerOverride {
    std::string manual_category_id;
    bool pinned = false;
    bool hidden = false;
    uint32_t launch_count = 0;
    int64_t last_launched_utc = 0;
};

struct AppDrawerState {
    AppDrawerSortMode sort_mode = AppDrawerSortMode::Smart;
    AppDrawerViewMode view_mode = AppDrawerViewMode::CategoryTabs;
    bool show_hidden = false;
    std::string last_category = "all";
    uint32_t next_custom_id = 1;
    std::vector<AppDrawerCategory> custom_categories;
    std::unordered_map<std::wstring, AppDrawerOverride> overrides; // key: canonical app_id
};

struct AppDrawerSection {
    std::string id;                 // "pinned", "cat:<id>", "alpha:<X>", "all"
    std::wstring title;             // L"已固定", L"开发工具", L"W", etc.
    wchar_t alpha_key = 0;          // L'\x2605'(★), L'A'..L'Z', L'#'
    std::vector<size_t> item_indices;
};

struct AppDrawerQueryResult {
    std::vector<AppDrawerItem> items;
    std::vector<AppDrawerSection> sections;
    std::vector<wchar_t> active_alpha_keys; // non-empty buckets for right-edge A-Z rail
    size_t total_visible = 0;
    size_t hidden_count = 0;
    // QueryDrawer only: indices into `items` of the "frequent" row (pinned first, then by use).
    std::vector<size_t> frequent_indices;
};

inline constexpr size_t kAppDrawerFrequentCount = 6;

// ---------------------------------------------------------------------------
// Pure Helpers: Pinyin, Alpha Bucket, Classification, Noise & Path
// ---------------------------------------------------------------------------

// Returns the lowercase ASCII Pinyin initial ('a'..'z') for a Chinese Hanzi character
// (using CP936 GB2312 Level-1 boundaries + Level-2/polyphonic app table) or an ASCII/
// fullwidth Latin letter; returns L'\0' for digits, punctuation, or unknown characters.
wchar_t ComputePinyinInitial(wchar_t ch) noexcept;

// Computes lowercase ASCII search initials for Chinese + English/CamelCase app names:
// e.g. L"微信" -> L"wx", L"哔哩哔哩" -> L"blbl", L"VS Code" -> L"vsc", L"PowerToys" -> L"pt".
std::wstring ComputePinyinInitials(std::wstring_view text);

// Computes the A-Z index bucket for a display name: L'A'..L'Z' (Pinyin-aware for Hanzi)
// or L'#' for digits, symbols, or empty names.
wchar_t ComputeAlphaBucket(std::wstring_view display_name) noexcept;

// Weighted rule-based auto-classifier returning one of the 9 kAppCat* built-in IDs.
std::string ClassifyApp(const AppDrawerRawItem& raw);

// Returns true for non-app Start Menu clutter (uninstallers, readme/help/manual/website links,
// SDK prompt noise) while preserving real developer tools and terminals.
bool IsAppDrawerNoise(std::wstring_view name, std::wstring_view target = {}) noexcept;

// Canonicalizes an app_id (trims whitespace, normalizes slashes, folds ASCII/Unicode to lowercase).
std::wstring NormalizeAppId(std::wstring_view raw_id);

// Derives "%LOCALAPPDATA%\\Pulse\\desktop_app_drawer.json" in the same directory as layout_state_path.
std::wstring DefaultAppDrawerStateFilePath(std::wstring_view layout_state_path);

// Built-in category table & helpers.
const std::vector<AppDrawerCategory>& BuiltinAppDrawerCategories();
bool IsBuiltinAppDrawerCategory(std::string_view category_id) noexcept;
bool IsCustomAppDrawerCategory(std::string_view category_id) noexcept;
std::wstring_view AppDrawerSortModeLabel(AppDrawerSortMode mode) noexcept;
std::wstring_view AppDrawerViewModeLabel(AppDrawerViewMode mode) noexcept;

// ---------------------------------------------------------------------------
// Persistence (pulse::json::Value + atomic ReplaceFile/MoveFileExW)
// ---------------------------------------------------------------------------

std::string SerializeAppDrawerStateJson(const AppDrawerState& state);
bool DeserializeAppDrawerStateJson(std::string_view utf8_json,
                                   AppDrawerState& out_state,
                                   std::string* out_error = nullptr);
bool SaveAppDrawerStateFile(const std::wstring& path, const AppDrawerState& state);
bool LoadAppDrawerStateFile(const std::wstring& path, AppDrawerState& out_state);

// ---------------------------------------------------------------------------
// Catalog Engine
// ---------------------------------------------------------------------------

class AppDrawerCatalog {
public:
    AppDrawerCatalog() = default;

    // Replaces the scanned application list (deduplicates by canonical app_id, computes
    // auto-category, Pinyin initials, alpha bucket, and applies current state overrides).
    void SetApps(std::vector<AppDrawerRawItem> raw_items);

    // Replaces the persisted user state (sanitizes invalid category references and refreshes items).
    void SetState(const AppDrawerState& state);

    const AppDrawerState& State() const noexcept { return state_; }

    // Returns built-in categories (optionally skipping empty ones) followed by all custom categories.
    std::vector<AppDrawerCategory> Categories(bool include_empty_builtin = false) const;

    // Looks up a built-in or custom category definition by ID.
    std::optional<AppDrawerCategory> FindCategory(std::string_view category_id) const;

    // Counts items in a category ID (also supports kAppCatAll and kAppCatPinned).
    size_t CategoryCount(std::string_view category_id, bool include_hidden = false) const;
    size_t PinnedCount() const noexcept;
    size_t HiddenCount() const noexcept;
    size_t TotalCount() const noexcept { return items_.size(); }

    // Looks up a single catalog item by app_id (normalized internally).
    std::optional<AppDrawerItem> FindItem(std::wstring_view app_id) const;

    // Executes a view/sort/category/search query.
    // - When search_query is non-empty, matches across ALL categories (ignoring active_category_id)
    //   against display name, Pinyin initials, target basename, AUMID, and category name.
    // - now_utc == 0 uses current wall-clock UTC seconds for Smart sort recency boost.
    AppDrawerQueryResult Query(std::string_view active_category_id,
                               std::wstring_view search_query = {},
                               int64_t now_utc = 0) const;

    // Drawer-shaped query. Searching ranks hits by relevance (best match first). The default
    // category-tab view returns one continuous grid (name order in "all", sort-mode order in a
    // category) plus `frequent_indices` for the "all" view. Grouped views defer to Query().
    AppDrawerQueryResult QueryDrawer(std::string_view active_category_id,
                                     std::wstring_view search_query = {},
                                     int64_t now_utc = 0) const;

    // State mutations (return true iff state actually changed).
    bool SetSortMode(AppDrawerSortMode mode);
    bool SetViewMode(AppDrawerViewMode mode);
    bool SetShowHidden(bool show_hidden);
    bool SetLastCategory(std::string_view category_id);

    bool TogglePinned(std::wstring_view app_id);
    bool SetPinned(std::wstring_view app_id, bool pinned);
    bool SetHidden(std::wstring_view app_id, bool hidden);
    bool SetManualCategory(std::wstring_view app_id, std::string_view category_id);
    bool ClearManualCategory(std::wstring_view app_id);
    bool RecordLaunch(std::wstring_view app_id, int64_t now_utc);

    // Custom category CRUD.
    // CreateCustomCategory returns the new "custom:<N>" ID, or "" if name is blank.
    std::string CreateCustomCategory(std::wstring_view name);
    bool RenameCustomCategory(std::string_view category_id, std::wstring_view new_name);
    // Deletes the custom category and clears manual_category_id overrides pointing to it.
    bool DeleteCustomCategory(std::string_view category_id);
    // Clears all custom categories and manual category overrides while preserving pins, hidden flags, and usage stats.
    bool ResetAllCategories();

private:
    void RebuildItems();
    bool IsValidCategoryId(std::string_view category_id) const noexcept;
    void PruneOverrideIfDefault(const std::wstring& norm_id);

    AppDrawerState state_;
    std::vector<AppDrawerRawItem> raw_items_;
    std::vector<AppDrawerItem> items_;
    std::unordered_map<std::wstring, size_t> id_to_index_;
};

} // namespace pulse::desktop::model
