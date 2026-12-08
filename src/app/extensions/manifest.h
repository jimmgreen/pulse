#pragma once

#include "../../ui/theme_look.h"
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::extensions {

inline constexpr size_t kMaxManifestBytes = 64 * 1024;
inline constexpr size_t kMaxIdBytes = 64;
inline constexpr size_t kMaxLabelBytes = 128;
inline constexpr size_t kMaxResources = 15;
inline constexpr size_t kMaxContributedCommands = 32;
inline constexpr size_t kMaxContributedIcons = 32;
inline constexpr size_t kMaxContributedFileHandlers = 32;
inline constexpr size_t kMaxContributedIconThemes = 8;
inline constexpr size_t kMaxIconThemeFileExtensions = 256;
inline constexpr size_t kMaxIconThemeFileNames = 128;
inline constexpr size_t kMaxIconThemeFolderNames = 128;
inline constexpr size_t kMaxAssetRelPathBytes = 256;
inline constexpr size_t kMaxShowcaseSummaryBytes = 256;
inline constexpr size_t kMaxShowcaseDescriptionBytes = 4096;
inline constexpr size_t kMaxShowcaseHighlightBytes = 160;
inline constexpr size_t kMaxShowcaseTags = 12;
inline constexpr size_t kMaxShowcaseHighlights = 8;

struct NativeFile {
    std::string path;
    std::string sha256;
};

struct NativeRuntime {
    int version = 1;
    std::string architecture;
    std::string library;
    std::string sha256;
    std::vector<NativeFile> files;
};

struct ManifestLocalizedText {
    std::string zh;
    std::string en;
    std::string tw;
};

struct ManifestIconLayer {
    std::string path_data;
    uint32_t draw_flags = 1u;
    uint32_t color_role = 0u;
    uint32_t argb = 0u;
    uint32_t stroke_width_milli = 0u;
    uint32_t opacity_milli = 1000u;
};

struct ManifestIconContribution {
    std::string id;
    uint32_t view_box_milli = 16000u;
    std::vector<ManifestIconLayer> layers;
};

struct ManifestCommandContribution {
    std::string id;
    ManifestLocalizedText title;
    ManifestLocalizedText detail;
    ManifestLocalizedText group;
    bool submenu = false;
    uint32_t flags = 0;       // PULSE_COMMAND_* presentation/visibility bitmask
    uint32_t icon = 0;        // built-in PULSE_ICON_* (0..67) when icon_name.empty()
    std::string icon_name;    // package custom icon id when non-empty
    uint32_t group_icon = 0;  // built-in PULSE_ICON_* for submenu header when group_icon_name.empty()
    std::string group_icon_name;
    uint32_t kinds = 0;       // bit 1 = files, bit 2 = directories, bit 4 = background
    uint32_t min_selection = 0;
    uint32_t max_selection = 0;
    std::vector<std::string> extensions;
    bool exclude_extensions = false;
    uint32_t virtual_key = 0;
    uint32_t modifiers = 0; // bit 1 = ctrl, bit 2 = shift, bit 4 = alt
};

enum class QuickSettingControlKind : uint8_t { Switch, Select, Button };

struct ManifestQuickSettingOption {
    std::string value;
    ManifestLocalizedText label;
};

struct ManifestQuickSettingCondition {
    std::string state;
    std::string equals;
    bool present = false;
};

struct ManifestQuickSettingControl {
    QuickSettingControlKind kind = QuickSettingControlKind::Switch;
    std::string state;
    std::string command;
    ManifestLocalizedText label;
    uint32_t width_dip = 0;
    std::vector<ManifestQuickSettingOption> options;
    ManifestQuickSettingCondition disabled_when;
    ManifestLocalizedText disabled_label;
};

struct ManifestQuickSettingRow {
    ManifestLocalizedText title;
    ManifestLocalizedText description;
    std::vector<ManifestQuickSettingControl> controls;
};

struct ManifestQuickMenuSample {
    std::string name;
    bool directory = false;
};

struct ManifestQuickMenuPreview {
    ManifestLocalizedText caption;
    std::string submenu_state;
    std::vector<ManifestQuickMenuSample> sample_entries;
};

struct ManifestQuickSettings {
    ManifestLocalizedText title;
    std::string ready_state;
    std::string status_state;
    std::vector<ManifestQuickSettingRow> rows;
    std::optional<ManifestQuickMenuPreview> menu_preview;
};

struct ManifestShowcase {
    std::string version;
    ManifestLocalizedText summary;
    ManifestLocalizedText description;
    std::string category;
    std::string publisher;
    ManifestLocalizedText engine;
    std::string license;
    std::string homepage;
    std::string source;
    uint32_t builtin_icon = 0;
    std::string icon_name;
    uint32_t icon_color = 0;
    bool has_icon_color = false;
    std::vector<std::string> tags;
    std::vector<ManifestLocalizedText> highlights;
    std::optional<ManifestQuickSettings> quick_settings;
};

enum class FileHandlerAction : uint8_t { Command, Preview };

struct ManifestFileHandlerContribution {
    std::string id;
    ManifestLocalizedText display_name;
    ManifestLocalizedText verb_label;
    std::vector<std::string> extensions;
    std::string command;
    FileHandlerAction action = FileHandlerAction::Command;
    std::string icon_resource;
    bool fallback_on_unassociated = false;
};

// contributes.layouts (layout packs, concept v5): a window layout as a 界面方案
// profile — pulseUiProfile 1, base and the layout keys — kept as compact JSON.
// May be declared with or without native code; Pulse applies one only after
// the user confirms the list of changes (设置 › 界面布局).
struct ManifestLayoutContribution {
    std::string id;
    ManifestLocalizedText name;
    std::string profile;  // UTF-8 JSON object
    // optionalExtensions: packages whose buttons, status items or panels the
    // profile places. 应用主题包 names them; their places stay empty until enabled.
    std::vector<std::string> optional_extensions;
};

// contributes.statusItems: up to 2 status bar items declared up front (as
// pulse.statusbar allows per package). The bar shows each, quietly and with this
// text, while the package's native runtime is not loaded; a layout places them
// as "ext:<id>" in ui_status_items. The runtime then adds the live item by id.
struct ManifestStatusItemContribution {
    std::string id;
    ManifestLocalizedText text;
    std::string icon;               // as PulseStatusItemDesc::icon; empty for none
    ManifestLocalizedText tooltip;  // empty: the text
};

// contributes.themes (theme packs): colors for the light and dark looks by
// ui/theme_tokens.h name, an optional accent, optional geometry metrics, the
// look the theme is made for, and optionally one of the same package's layouts.
// May be declared with or without native code.
struct ManifestThemeColor {
    uint16_t token = 0;   // index into ui::kThemeTokenNames
    uint32_t rgba = 0;    // 0xRRGGBBAA
};
struct ManifestThemeMetrics {
    std::optional<float> radius_window;    // 0..24 DIP
    std::optional<float> radius_control;   // 0..16 DIP
    std::optional<float> radius_flyout;    // 0..20 DIP
    std::optional<float> focus_ring;       // 1..4 DIP
    std::optional<float> scrollbar_width;  // 2..12 DIP

    bool Any() const noexcept {
        return radius_window.has_value() || radius_control.has_value() ||
               radius_flyout.has_value() || focus_ring.has_value() ||
               scrollbar_width.has_value();
    }
};
enum class ManifestThemeBase : uint8_t { System, Light, Dark };

struct ManifestThemeWallpaper {
    std::string light;  // package-relative .png/.jpg/.jpeg/.webp path, or empty
    std::string dark;   // package-relative .png/.jpg/.jpeg/.webp path, or empty

    bool Any() const noexcept { return !light.empty() || !dark.empty(); }
};

enum class ManifestMaterialEffect : uint8_t { None, Acrylic, Mica, MicaAlt, LiquidGlass };
enum class ManifestGlassStyle : uint8_t { Clear, Balanced, Frosted, Prism };

// material.glass: the liquid-glass recipe. Optics as in 设置 › 液态玻璃; the tint
// colours the glass, its alpha being the strength ({light, dark} per glass polarity).
struct ManifestThemeGlass {
    std::optional<ManifestGlassStyle> style;
    std::optional<int> opacity;     // 0..100
    std::optional<int> thickness;   // 6..64
    std::optional<double> ior;      // 1.05..2.40
    std::optional<int> dispersion;  // 0..50
    std::optional<int> glare;       // 0..120
    std::optional<int> angle;       // -180..180
    std::optional<int> frost;       // 0..100
    std::optional<uint32_t> tint_light;  // 0xRRGGBBAA
    std::optional<uint32_t> tint_dark;   // 0xRRGGBBAA

    bool Any() const noexcept {
        return style.has_value() || opacity.has_value() || thickness.has_value() || ior.has_value() ||
               dispersion.has_value() || glare.has_value() || angle.has_value() || frost.has_value() ||
               tint_light.has_value() || tint_dark.has_value();
    }
};

struct ManifestThemeMaterial {
    std::optional<ManifestMaterialEffect> effect;
    std::optional<int> panel_transparency;  // 0..90
    std::optional<int> wallpaper_blur;      // 0..40
    std::optional<int> frame_transparency;  // 0..100
    ManifestThemeGlass glass;

    bool Any() const noexcept {
        return effect.has_value() || panel_transparency.has_value() ||
               wallpaper_blur.has_value() || frame_transparency.has_value() || glass.Any();
    }
};

struct ManifestThemeContribution {
    std::string id;
    ManifestLocalizedText name;
    ManifestThemeBase base = ManifestThemeBase::System;
    bool has_accent = false;
    uint32_t accent_rgb = 0;  // 0xRRGGBB
    bool has_accent_dark = false;   // accentDark: the accent in the dark look
    uint32_t accent_dark_rgb = 0;   // 0xRRGGBB
    // variantNames: what the light and dark looks are called (晨雾 / 夜潮); both or neither.
    ManifestLocalizedText variant_light;
    ManifestLocalizedText variant_dark;
    std::vector<ManifestThemeColor> light;
    std::vector<ManifestThemeColor> dark;
    ManifestThemeMetrics metrics;
    ManifestThemeWallpaper wallpaper;
    ManifestThemeMaterial material;
    ui::ThemeAppearance appearance;  // 对比度 / 选中样式 / 标签页 / 图标 defaults
    std::string layout;       // contributes.layouts id, or empty
    std::string icon_theme;   // contributes.iconThemes id, or empty
};

// contributes.iconThemes (icon theme packs, 1..8): maps file extensions, file
// names, folder names and defaults to package-relative .svg files or "icon:<id>"
// references reusing contributes.icons / built-in icons. Allowed without native.
enum class ManifestIconThemeBase : uint8_t { Fallback, Replace };
enum class ManifestIconRefKind : uint8_t { None, BuiltinIcon, CustomIcon, SvgAsset };

struct ManifestIconRef {
    ManifestIconRefKind kind = ManifestIconRefKind::None;
    uint32_t builtin_icon = 0;  // PULSE_ICON_* when kind == BuiltinIcon
    std::string custom_icon;    // contributes.icons id when kind == CustomIcon
    std::string svg_path;       // package-relative .svg path when kind == SvgAsset

    bool Empty() const noexcept { return kind == ManifestIconRefKind::None; }
};

struct ManifestIconThemeMapping {
    std::string key;
    ManifestIconRef icon;
};

struct ManifestIconThemeContribution {
    std::string id;
    ManifestLocalizedText name;
    ManifestIconThemeBase base = ManifestIconThemeBase::Fallback;
    ManifestIconRef default_file;
    ManifestIconRef default_folder;
    ManifestIconRef default_folder_open;
    std::vector<ManifestIconThemeMapping> file_extensions;
    std::vector<ManifestIconThemeMapping> file_names;
    std::vector<ManifestIconThemeMapping> folder_names;

    bool HasAnyRule() const noexcept {
        return !default_file.Empty() || !default_folder.Empty() || !default_folder_open.Empty() ||
               !file_extensions.empty() || !file_names.empty() || !folder_names.empty();
    }
};

struct ManifestAssetRef {
    std::string path;
    bool is_icon = false;
};

// When a native package is activated (manifest "activation"). Default: Startup when
// the manifest declares no contributes.commands (nothing else would start it for its
// status items, columns or hooks) or declares the context.events resource (it wants
// folder/selection/file-operation events from the start), otherwise OnDemand.
// See StartsWithWindow().
enum class ManifestActivation { Default, OnDemand, Startup };

struct Manifest {
    int api_version = 1;
    ManifestActivation activation = ManifestActivation::Default;
    std::optional<NativeRuntime> native;
    std::string id;
    std::string name;
    std::vector<std::string> resources;
    std::vector<ManifestIconContribution> icon_contributions;
    bool command_contributions_declared = false;
    std::vector<ManifestCommandContribution> command_contributions;
    std::vector<ManifestFileHandlerContribution> file_handlers;
    std::vector<ManifestLayoutContribution> layouts;
    std::vector<ManifestStatusItemContribution> status_items;
    std::vector<ManifestThemeContribution> themes;
    std::vector<ManifestIconThemeContribution> icon_themes;
    std::optional<ManifestShowcase> showcase;
    bool StartsWithWindow() const noexcept {
        if (activation != ManifestActivation::Default) return activation == ManifestActivation::Startup;
        if (!command_contributions_declared || command_contributions.empty()) return true;
        for (const auto& resource : resources)
            if (resource == "context.events") return true;
        return false;
    }
};

struct ManifestResult {
    std::optional<Manifest> manifest;
    std::string error;
    explicit operator bool() const noexcept { return manifest.has_value(); }
};

bool IsForbiddenAssociationExtension(std::string_view ext) noexcept;
// Pure syntax validation for package-relative asset paths (no disk I/O).
bool IsSafePackageAssetRelPath(std::string_view rel, std::span<const std::string_view> allowed_exts) noexcept;
bool IsSafePackageAssetRelPath(std::string_view rel, std::initializer_list<std::string_view> allowed_exts) noexcept;
// Collects deduplicated sorted visual asset relative paths declared by themes and iconThemes.
std::vector<ManifestAssetRef> CollectManifestAssetRefs(const Manifest& manifest);
// Labels are UTF-8; limits apply to bytes. IDs use ASCII letters, digits, ._-.
ManifestResult ParseManifest(std::string_view utf8);
void SyncManifestIcons(const Manifest& manifest);

} // namespace pulse::extensions