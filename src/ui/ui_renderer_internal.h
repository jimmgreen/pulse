#include "window_glass_controls.h"
#include "ellipsis_layout_cache.h"
#include "pane_layout_strip.h"
#include "picker_preview_layout.h"
// ui_renderer_internal.h — Draw + HitTest shared geometry (not a public API).
#pragma once
#include <list>
#include "ui_renderer.h"
#include "store_icons.h"
#include "settings_dialog_records.h"
#include "layer_alphas.h"
#include "empty_state_layout.h"
#include "bloom_accent_picker.h"
#include "../common/localization.h"
#include "typography.h"
#include "name_highlight.h"
#include "settings_page_ids.h"
#include "startup_dialog_info.h"
#include "../app/places.h"
#include "../app/device_registry.h"
#include "../app/cloud_roots.h"
#include "../app/folder_alias.h"
#include "../app/builtin_menu_items.h"
#include "../app/search_query.h"
#include "../common/text_format.h"
#include "../common/display_path.h"
#include "preview_format_catalog.h"
#include "../common/preview_extensions.h"
#include "../common/ffmpeg_tool.h"
#include "link_type_text.h"
#include "recent_day_label.h"
#include "drive_capacity.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>
#include "known_extensions.h"

namespace pulse::ui {
// 旧名 fluent:: 已改为 glass::（glass_painter.h，只画液态玻璃库控件）。别人尚未提交的
// ui_settings_core.cpp 还写着 fluent::，这一行只为它保留；那份改动落地后删除。
namespace fluent = glass;


namespace {

struct TextWidthKey {
    IDWriteTextFormat* format = nullptr;
    std::wstring text;
    std::uint64_t generation = 0;

    bool operator==(const TextWidthKey&) const = default;
};

struct TextWidthLookup {
    IDWriteTextFormat* format = nullptr;
    std::wstring_view text;
    std::uint64_t generation = 0;
};

struct TextWidthKeyHash {
    using is_transparent = void;

    static size_t Hash(IDWriteTextFormat* format, std::wstring_view value,
                       std::uint64_t generation) noexcept {
        const size_t pointer = std::hash<void*>{}(format);
        const size_t text = std::hash<std::wstring_view>{}(value);
        const size_t version = std::hash<std::uint64_t>{}(generation);
        return pointer ^ (text + 0x9e3779b9u + (pointer << 6) + (pointer >> 2)) ^
               (version + (text << 6) + (text >> 2));
    }

    size_t operator()(const TextWidthKey& key) const noexcept {
        return Hash(key.format, key.text, key.generation);
    }

    size_t operator()(const TextWidthLookup& key) const noexcept {
        return Hash(key.format, key.text, key.generation);
    }
};

struct TextWidthKeyEqual {
    using is_transparent = void;

    bool operator()(const TextWidthKey& a, const TextWidthKey& b) const noexcept {
        return a == b;
    }

    bool operator()(const TextWidthKey& a, const TextWidthLookup& b) const noexcept {
        return a.format == b.format && a.text == b.text && a.generation == b.generation;
    }

    bool operator()(const TextWidthLookup& a, const TextWidthKey& b) const noexcept {
        return a.format == b.format && a.text == b.text && a.generation == b.generation;
    }
};

using TextWidthLru = std::list<const TextWidthKey*>;
struct TextWidthValue { float width; TextWidthLru::iterator position; };
thread_local TextWidthLru g_text_width_lru;
thread_local size_t g_text_width_bytes = 0;
thread_local std::unordered_map<TextWidthKey, TextWidthValue, TextWidthKeyHash, TextWidthKeyEqual>
    g_text_width_cache;
constexpr size_t kTextWidthCacheLimit = 4096;

void ClearTextWidthCache() {
    g_text_width_bytes = 0;
    g_text_width_lru.clear();
    g_text_width_cache.clear();
}

    // Transparent fill: button resting state (hover fill drawn on interaction).
    constexpr D2D1_COLOR_F kTransparent{0.0f, 0.0f, 0.0f, 0.0f};
    // Split panes reserve room before the title for the focused-pane dot, in
    // every pane so titles do not shift when focus moves.

    // The unfocused frame of a pane card (and the docked AI panel's card):
    // a thin light card over a wallpaper takes a soft white edge instead of
    // the gray one, which reads as a dirty line on the image.
    inline D2D1_COLOR_F CardFrameColor(const Theme& theme, bool dark, float card_alpha) noexcept {
        if (!dark && card_alpha < 0.9f) return D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.55f);
        return theme.stroke_card;
    }
    inline float WallpaperBlurDip(int wallpaper_blur) noexcept {
        return static_cast<float>(std::clamp(wallpaper_blur, 0, 40));
    }
    constexpr int kPanelTransparencyMax = 90;
    constexpr int kWallpaperBlurMax = 40;
    constexpr int kFrameTransparencyMax = 100;
    // Settings slider track inside the three segment cells the layout reserves;
    // the right 50 DIPs hold the value label (界面布局 › 尺寸: kUiMetricValueW, room for "300 px").
    constexpr float kUiMetricValueW = 64.0f;
    struct SettingsSliderGeom { float left = 0.0f, right = 0.0f, cy = 0.0f; };
    inline SettingsSliderGeom SettingsSlider(const D2D1_RECT_F* cells, float scale, float value_w = 50.0f) noexcept {
        return {cells[0].left + 9.0f * scale, cells[2].right - value_w * scale,
                (cells[0].top + cells[0].bottom) * 0.5f - 5.0f * scale};
    }
    inline int SettingsSliderValue(const SettingsSliderGeom& g, float x, int max_value) noexcept {
        const float t = std::clamp((x - g.left) / (std::max)(1.0f, g.right - g.left), 0.0f, 1.0f);
        return static_cast<int>(t * static_cast<float>(max_value) + 0.5f);
    }
    constexpr float kTabMinW = 96.0f;  // crowded tabs stop here and the strip scrolls
    constexpr float kTabMaxW = 240.0f;
    constexpr float kTabPinnedW = 36.0f; // Chrome pinned tab: icon-only square
    constexpr float kTabPinnedNamedW = 112.0f;
    constexpr float kTabCloseAlwaysW = 140.0f; // narrower inactive tabs show close on hover
    constexpr float kTabActiveMinW = 120.0f;  // crowded active tab: minimum + room for close
    constexpr float kTabScrollArrowW = 24.0f;
    constexpr float kTabClosePadDip = 10.0f;
    constexpr float kTabCloseSizeDip = 16.0f;
    constexpr float kTabIconLeftDip = 10.0f;   // folder icon inset in a title-bar tab
    constexpr float kTabTitleLeftDip = 28.0f;  // title start: icon + gap
    constexpr float kCommandIconButtonDip = 32.0f;
    constexpr float kCommandIconStepDip = 34.0f;
    constexpr float kRecentControlsDip = 40.0f;
    constexpr float kSearchFiltersDip = 40.0f;
    constexpr float kTagQueryRowDip = 40.0f;      // tag view condition bar
    constexpr float kTagQueryRefineDip = 32.0f;   // its 细分 row, when there is one
    // d2d1.lib does not export the effect CLSIDs; define the shadow one locally.
    // (CLSID_D2D1Shadow from d2d1effects.h; same idiom as glass_menu.cpp.)
    constexpr GUID kShadowEffectClsid = { 0xC67EA361, 0x1863, 0x4e69,
        { 0x89, 0xDB, 0x69, 0x5D, 0x3E, 0x9D, 0x5B, 0x53 } };
    // Segoe Fluent Icons codepoints (fall back to text if font missing).
    constexpr const wchar_t* kIconHome = L"\xE80F";
    constexpr const wchar_t* kIconBack = L"\xE72B";
    constexpr const wchar_t* kIconForward = L"\xE72A";
    constexpr const wchar_t* kIconUp = L"\xE898";
    constexpr const wchar_t* kIconRefresh = L"\xE72C";
    constexpr const wchar_t* kIconAdd = L"\xE710";
    constexpr const wchar_t* kIconCut = L"\xE8C6";
    constexpr const wchar_t* kIconCopy = L"\xE8C8";
    constexpr const wchar_t* kIconPaste = L"\xE77F";
    constexpr const wchar_t* kIconRename = L"\xE8AC";
    constexpr const wchar_t* kIconDelete = L"\xE74D";
    constexpr const wchar_t* kIconSplit = L"\xE8A9";
    constexpr const wchar_t* kIconDetailsOpen = L"\xE8A0";
    constexpr const wchar_t* kIconDetailsClose = L"\xE89F";
    constexpr const wchar_t* kIconView = L"\xE700";
    constexpr const wchar_t* kIconSearch = L"\xE721";
    constexpr const wchar_t* kIconInfo = L"\xE946";
    constexpr const wchar_t* kIconFilter = L"\xE71C";
    constexpr const wchar_t* kIconTheme = L"\xE793";
    constexpr const wchar_t* kIconSettings = L"\xE713";
    constexpr const wchar_t* kIconMinimize = L"\xE921";
    constexpr const wchar_t* kIconMaximize = L"\xE922";
    constexpr const wchar_t* kIconRestore = L"\xE923";
    constexpr const wchar_t* kIconClose = L"\xE711";
    constexpr const wchar_t* kIconFolder = L"\xE8B7";
    constexpr const wchar_t* kIconFile = L"\xE8A5";
    constexpr const wchar_t* kIconTray = L"\xE8A1";
    constexpr const wchar_t* kIconChevronRight = L"\xE76C";
    constexpr const wchar_t* kIconChevronLeft = L"\xE76B";
    constexpr const wchar_t* kIconChevronUp = L"\xE70E";
    constexpr const wchar_t* kIconChevronDown = L"\xE70D";
    constexpr const wchar_t* kIconCloseSmall = L"\xE711";
    constexpr const wchar_t* kIconPinFilled = L"\xE841";
    // The 别名 mark (14 DIP) and its gaps.
    constexpr float kAliasMarkDip = 14.0f;
    constexpr float kCrumbAliasMarkDip = 19.0f;   // breadcrumb: mark + 5
    constexpr float kListAliasMarkDip = 22.0f;    // list row: mark + 8

    std::wstring JoinDirName(const std::wstring& dir, const std::wstring& name) {
        if (name.empty()) return dir;
        if (dir.empty()) return name;
        if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
        return dir + L'\\' + name;
    }

    std::wstring FormatListType(const std::wstring& name, bool isDir) {
        using pulse::l10n::StringId;
        if (isDir) return pulse::l10n::Get(StringId::TypeFolder);
        const size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos || dot == 0 || dot + 1 >= name.size())
            return pulse::l10n::Get(StringId::TypeFile);
        std::wstring ext = name.substr(dot + 1);
        for (auto& c : ext) c = std::towlower(c);
        if (ext == L"txt" || ext == L"md" || ext == L"log") return pulse::l10n::Get(StringId::TypeTextDocument);
        if (ext == L"png" || ext == L"jpg" || ext == L"jpeg" || ext == L"gif" || ext == L"bmp" || ext == L"webp") return pulse::l10n::Get(StringId::TypeImage);
        if (ext == L"mp4" || ext == L"mkv" || ext == L"avi" || ext == L"mov") return pulse::l10n::Get(StringId::TypeVideo);
        if (ext == L"mp3" || ext == L"wav" || ext == L"flac") return pulse::l10n::Get(StringId::TypeAudio);
        if (ext == L"zip" || ext == L"rar" || ext == L"7z") return pulse::l10n::Get(StringId::TypeArchive);
        if (ext == L"exe" || ext == L"msi") return pulse::l10n::Get(StringId::TypeApplication);
        if (ext == L"dwg") return L"AutoCAD " + pulse::l10n::Get(StringId::TypeFile);
        return pulse::l10n::Get(StringId::TypeFile);
    }

    // "This PC" rows: the drive kind instead of "Folder".
    inline std::wstring DriveTypeText(uint8_t drive_type) {
        using pulse::l10n::StringId;
        switch (drive_type) {
        case DRIVE_FIXED: return pulse::l10n::Get(StringId::LocalDisk);
        case DRIVE_REMOVABLE: return pulse::l10n::Get(StringId::RemovableDisk);
        case DRIVE_REMOTE: return pulse::l10n::Get(StringId::NetworkDrive);
        case DRIVE_CDROM: return pulse::l10n::Get(StringId::CdDrive);
        case DRIVE_RAMDISK: return pulse::l10n::Get(StringId::RamDisk);
        default: return pulse::l10n::Get(StringId::Drive);
        }
    }

    // Protected operating-system items are hidden *and* system (Explorer's
    // "protected operating system files"). A folder with only the system bit is
    // just a customized folder and stays normal.
    inline bool IsProtectedSystemEntry(DWORD attrs) noexcept {
        constexpr DWORD kMask = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
        return (attrs & kMask) == kMask;
    }

    // Hidden entries render faded (icon and name) so they read as background
    // content; protected system items fade further and carry a shield badge.
    inline float HiddenEntryAlpha(DWORD attrs) noexcept {
        if (IsProtectedSystemEntry(attrs)) return 0.42f;
        return (attrs & FILE_ATTRIBUTE_HIDDEN) ? 0.50f : 1.0f;
    }

    // Name color that matches HiddenEntryAlpha: secondary text for hidden items,
    // a step lighter for protected system items.
    inline D2D1_COLOR_F HiddenEntryNameColor(DWORD attrs, const Theme& theme,
                                             D2D1_COLOR_F normal) noexcept {
        if (IsProtectedSystemEntry(attrs)) {
            D2D1_COLOR_F c = theme.text_secondary;
            c.a *= 0.78f;
            return c;
        }
        if (attrs & FILE_ATTRIBUTE_HIDDEN) return theme.text_secondary;
        return normal;
    }

    // Opaque shield badge on the bottom-right of a protected item's artwork.
    inline void DrawProtectedBadge(ID2D1DeviceContext* dc, const D2D1_RECT_F& art,
                                   float scale, const Theme& theme) {
        if (!dc) return;
        const float art_size = (std::min)(art.right - art.left, art.bottom - art.top);
        if (art_size <= 0.0f) return;
        const float d = std::clamp(art_size * 0.42f, 11.0f * scale, 18.0f * scale);
        const float cx = art.right - d * 0.25f;
        const float cy = art.bottom - d * 0.25f;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
        D2D1_COLOR_F plate = theme.surface_flyout;
        plate.a = 1.0f;
        if (FAILED(dc->CreateSolidColorBrush(plate, &brush))) return;
        const D2D1_ELLIPSE circle = D2D1::Ellipse(D2D1::Point2F(cx, cy), d * 0.5f, d * 0.5f);
        dc->FillEllipse(circle, brush.Get());
        D2D1_COLOR_F ring = theme.text;
        ring.a = 0.16f;
        brush->SetColor(ring);
        dc->DrawEllipse(circle, brush.Get(), (std::max)(1.0f, scale));
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> shield;
        if (!factory || FAILED(factory->CreatePathGeometry(&shield))) return;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(shield->Open(&sink))) return;
        // Shield outline in a 12-unit box, scaled into the badge.
        const float u = d * 0.62f / 12.0f;
        const float ox = cx - 6.0f * u;
        const float oy = cy - 6.0f * u;
        const auto P = [&](float x, float y) { return D2D1::Point2F(ox + x * u, oy + y * u); };
        sink->BeginFigure(P(6.0f, 0.8f), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(P(10.4f, 2.4f));
        sink->AddLine(P(10.4f, 5.7f));
        sink->AddBezier(D2D1::BezierSegment(P(10.4f, 8.5f), P(8.5f, 10.5f), P(6.0f, 11.2f)));
        sink->AddBezier(D2D1::BezierSegment(P(3.5f, 10.5f), P(1.6f, 8.5f), P(1.6f, 5.7f)));
        sink->AddLine(P(1.6f, 2.4f));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (FAILED(sink->Close())) return;
        brush->SetColor(theme.text_secondary);
        dc->FillGeometry(shield.Get(), brush.Get());
    }

    const ListEntryView& MakeVisibleEntry(const PaneViewModel& vm, size_t index) {
        static const ListEntryView empty{};
        if (!vm.snapshot) return index < vm.entries.size() ? vm.entries[index] : empty;

        if (!vm.row_cache) vm.row_cache = std::make_shared<RowPresentationCache>();
        auto& cache = *vm.row_cache;
        const uint64_t alias_revision = app::AliasStore::Instance().Revision();
        const uint64_t extension_revision = KnownExtensionsRevision(vm.show_file_extensions);
        const uint64_t places_revision = vm.tag_catalog ? vm.tag_catalog->TagRevision() : 0;
        if (cache.snapshot != vm.snapshot || cache.alias_revision != alias_revision ||
            cache.extension_revision != extension_revision || cache.places_revision != places_revision) {
            cache.snapshot = vm.snapshot;
            cache.alias_revision = alias_revision;
            cache.extension_revision = extension_revision;
            cache.places_revision = places_revision;
            cache.rows.clear();
            cache.order.clear();
        }
        if (const auto found = cache.rows.find(index); found != cache.rows.end())
            return found->second;

        index::ContentResultStore::Row stored;
        if (vm.content_results && !vm.content_results->Get(index, stored)) return empty;
        if (!vm.content_results && index >= vm.snapshot->size()) return empty;
        const fs::DirEntry& source = vm.content_results ? stored.entry : (*vm.snapshot)[index];
        const bool penetrated = !source.link_target.empty();
        ListEntryView entry;
        // Keep the on-disk name, including .lnk. Stripping hid the suffix and
        // made the icon cache treat resolved shortcuts as extensionless files.
        entry.name = source.name;
        // A folder in the Recycle Bin shows the total its $I record holds, as
        // Explorer does (an empty one reads 0 B, not a blank that looks
        // unknown); it is no longer at its path for a folder-size scan.
        entry.size_text = penetrated
            ? (source.link_target_is_dir ? L"" : pulse::format::ByteSize(source.link_target_size, true))
            : ((source.is_dir && source.recycle_path.empty()) || source.pc_launcher
                   ? L"" : pulse::format::ByteSize(source.size, source.recycle_path.empty() || !source.is_dir));
        // A zero FILETIME means "no time" (drives, servers, index rows without
        // it), not 1601-01-01.
        const auto list_time = [](const FILETIME& time) {
            return time.dwLowDateTime || time.dwHighDateTime ? pulse::format::LocalFileTime(time)
                                                             : std::wstring();
        };
        const auto time_value = [](const FILETIME& time) {
            return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        };
        entry.date_text = list_time(source.mtime);
        entry.created_text = list_time(source.ctime);
        entry.accessed_text = list_time(source.atime);
        entry.created_value = time_value(source.ctime);
        entry.accessed_value = time_value(source.atime);
        entry.path = !source.full_path.empty() ? source.full_path
                     : (fs::IsVirtualPath(vm.path) ? L"" : JoinDirName(vm.path, source.name));
        if (!entry.path.empty()) entry.alias = app::AliasStore::Instance().Shown(entry.path);
        entry.thumb_path = !source.recycle_path.empty() ? source.recycle_path
            : (!source.is_dir && fs::IsDevicePath(entry.path) ? source.shell_id : std::wstring());
        entry.attrs = source.attrs;
        entry.size_value = source.size;
        entry.modified_value = (static_cast<uint64_t>(source.mtime.dwHighDateTime) << 32) |
                               source.mtime.dwLowDateTime;
        entry.is_dir = penetrated ? source.link_target_is_dir : source.is_dir;
        // The suffix belongs to the shortcut file, not to its target folder.
        entry.hidden_ext = HiddenExtensionLength(entry.name, source.is_dir,
            vm.show_file_extensions < 0 ? HideKnownExtensions() : !vm.show_file_extensions);
        entry.is_reparse = source.is_reparse;
        entry.link_kind = fs::ClassifyLink(source.attrs, source.reparse_tag);
        entry.is_link = entry.link_kind != fs::LinkKind::None ||
            (!source.is_dir && IsShortcutName(source.name));
        entry.link_destination = source.link_destination;
        entry.cloud_recall = source.cloud_recall;
        if (vm.tag_catalog && source.attrs == 0 && !entry.path.empty()) {
            app::PlaceItemKind known_kind = app::PlaceItemKind::Unknown;
            if (const app::StarredItem* starred = vm.tag_catalog->FindStarred(entry.path))
                known_kind = starred->kind;
            else if (const app::RecentItem* recent = vm.tag_catalog->FindRecent(entry.path))
                known_kind = recent->kind;
            if (known_kind != app::PlaceItemKind::Unknown)
                entry.is_dir = known_kind == app::PlaceItemKind::Folder;
            entry.type_text = pulse::l10n::Get(pulse::l10n::StringId::Unavailable);
        } else {
            entry.type_text = FormatListType(
                penetrated ? fs::StripLnkSuffix(source.name) : source.name, entry.is_dir);
        }
        if (source.drive_type != 0)
            entry.type_text = DriveTypeText(source.drive_remote_like ? static_cast<uint8_t>(DRIVE_REMOTE) : source.drive_type);
        if (source.drive_type != 0 && source.drive_locked)
            entry.type_text += L" \u00B7 " + pulse::l10n::Get(pulse::l10n::StringId::DriveBitLockerLocked);
        else if (source.drive_type != 0 && !source.drive_fs.empty())
            entry.type_text += L" \u00B7 " + source.drive_fs;   // 本地磁盘 · NTFS
        entry.drive_row = source.drive_type != 0;
        if (entry.link_kind != fs::LinkKind::None) entry.type_text = LinkTypeText(entry.link_kind);
        if (source.drive_type != 0 && source.drive_total > 0) {
            const uint64_t free_bytes = std::min(source.drive_free, source.drive_total);
            entry.drive_used = static_cast<float>(
                static_cast<double>(source.drive_total - free_bytes) /
                static_cast<double>(source.drive_total));
            entry.drive_free = free_bytes;
            entry.drive_total = source.drive_total;
            DriveSpaceText space = DriveTileSpaceText(free_bytes, source.drive_total);
            entry.drive_space_text = std::move(space.text);
            entry.drive_space_bold_start = static_cast<uint32_t>(space.bold_start);
            entry.drive_space_bold_length = static_cast<uint32_t>(space.bold_length);
        }
        entry.drive_mounted = source.drive_type != 0 && source.drive_remote_like;
        entry.net_kind = source.net_kind;
        if (source.pc_launcher) {
            entry.launcher_rgb = source.pc_launcher == 2 ? 0x2F8CF0u : source.pc_launcher == 3 ? 0x2F6FD6u : 0x60A5FAu;
            const std::wstring folder = app::ThisPcLauncherFolder(source.full_path);
            if (!folder.empty()) {
                if (const auto root = app::CloudRootForPath(folder)) entry.thumb_path = root->icon_path;
            }
            std::wstring text = pulse::l10n::Get(folder.empty()
                ? pulse::l10n::StringId::ThisPcLauncherOpensApp : pulse::l10n::StringId::OpenFolder);
            if (const size_t at = text.find(L"{name}"); at != std::wstring::npos) {
                std::wstring name = source.name;
                // CJK text around a Latin name gets a space ("打开 WPS网盘程序").
                const auto latin = [](wchar_t c) { return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); };
                if (!name.empty() && at > 0 && text[at - 1] >= 0x2E80 && latin(name.front())) name.insert(name.begin(), L' ');
                if (!name.empty() && at + 6 < text.size() && text[at + 6] >= 0x2E80 && latin(name.back())) name.push_back(L' ');
                text.replace(at, 6, name);
            }
            entry.type_text = std::move(text);
        }
        if (source.pc_device & fs::kPcDevicePlaceholder) {
            entry.device = source.pc_device;  // no phone: how to connect one
            entry.type_text = pulse::l10n::Get(pulse::l10n::StringId::DeviceNoneHint);
        } else if (source.pc_device) {
            // Phones: 手机 / iPhone · 只读, then 未解锁 while waiting for Allow / Trust.
            entry.device = source.pc_device;
            const bool iphone = (source.pc_device & fs::kPcDeviceIPhone) != 0;
            entry.type_text = iphone ? L"iPhone \u00B7 " + pulse::l10n::Get(pulse::l10n::StringId::DeviceReadOnlyChip)
                                     : pulse::l10n::Get(pulse::l10n::StringId::DeviceKindPhone);
            if (source.pc_device & fs::kPcDeviceLocked)
                entry.type_text += L" \u00B7 " + pulse::l10n::Get(pulse::l10n::StringId::DeviceLockedChip);
            // Storages from the registry's listing; This PC re-lists on every change.
            for (const auto& device : app::DeviceRegistry::Instance().Devices()) {
                if (fs::FormatDevicePath(fs::DevicePath{device.key, L"", {}}) != source.full_path) continue;
                for (const auto& storage : device.storages) {
                    ListEntryView::DeviceBar bar;
                    bar.label = storage.name;
                    if (storage.total > 0) {
                        const uint64_t free_bytes = std::min(storage.free, storage.total);
                        bar.used = static_cast<float>(static_cast<double>(storage.total - free_bytes) /
                                                      static_cast<double>(storage.total));
                        wchar_t left[96]{};
                        swprintf_s(left, pulse::l10n::Get(pulse::l10n::StringId::DeviceStorageFreeFormat).c_str(),
                                   pulse::format::ByteSize(free_bytes).c_str());
                        bar.free_text = left;
                    }
                    // FAT32 cards cannot take files over 4 GB (copy checks it, D5).
                    if (_wcsicmp(storage.file_system.c_str(), L"FAT32") == 0)
                        bar.free_text += bar.free_text.empty() ? L"FAT32" : L" \u00B7 FAT32";
                    entry.device_bars.push_back(std::move(bar));
                }
                break;
            }
        }
        entry.record_only = source.change_record_only;
        if (!source.change_type_text.empty()) entry.type_text = source.change_type_text;
        entry.starred = vm.tag_catalog && !entry.path.empty() &&
            vm.tag_catalog->IsStarred(entry.path);
        if(vm.content_results) entry.snippet = std::move(stored.snippet);
        else if (vm.search_snippets && index < vm.search_snippets->size())
            entry.snippet = (*vm.search_snippets)[index];
        if (entry.starred) {
            if (const app::StarredItem* starred = vm.tag_catalog->FindStarred(entry.path)) {
                entry.badge = starred->badge;
                entry.badge_color = HexColor(starred->badge_rgb);
            }
        }
        if (!source.recycle_path.empty()) {
            const auto label = pulse::l10n::Get(pulse::l10n::StringId::RecycleBin);
            entry.badge = label;
            entry.badge_color = HexColor(0x808080);
            entry.type_text = label + L" \u00B7 " + entry.type_text;
        }
        constexpr size_t kMaxCachedRows = 256;
        if (cache.rows.size() >= kMaxCachedRows && !cache.order.empty()) {
            cache.rows.erase(cache.order.front());
            cache.order.pop_front();
        }
        cache.order.push_back(index);
        return cache.rows.emplace(index, std::move(entry)).first->second;
    }

    struct SidebarSlot {
        enum Kind {
            Header,
            Item,
            Drive,
            Tag,
            // Rail only: a section's own row (always present, so the section
            // can be folded from it). sub 0 = the short title row, sub 1 = the
            // icon row that stands in for a folded section's rows.
            Rail,
            // Rail only: "+N" chip standing in for section rows that do not fit
            // (batch = how many rows it replaces). Drawn, never hit.
            RailMore,
            TrayPanel,
            TrayRelease,
            TrayClear
        } kind = Header;
        D2D1_RECT_F rc{};
        D2D1_RECT_F clip{};  // nested favorites viewport, or empty for ordinary rows
        // Wide layout: where the scrolled rows end (above the tray's gap). A
        // row the edge runs through stays in the layout, drawn and hit only
        // above it, so rows leave at the bottom as they do at the top instead
        // of popping out whole. 0 = no edge (rail, the tray itself).
        float content_bottom = 0.0f;
        int group = -1;
        int item = -1;
        int run = -1;
        int batch = -1;
        int sub = -1;
    };

    struct SidebarMetrics {
        float scale = 1.0f;
        float pad = 8.0f;
        float headerH = 36.0f;
        float available_width = 0.0f;
        float itemH = 32.0f;
        float driveH = 60.0f;   // name + percent, bar, free · total
        float tagH = 26.0f;
        float itemGap = 2.0f;
        float groupGap = 16.0f;
        float trayInner = 8.0f;
        float trayHeaderH = 22.0f;
        float trayHelperH = 28.0f;
        float trayDeckH = 102.0f;
        float badgeW = 40.0f;
        float actionW = 44.0f;
    };

    SidebarMetrics MakeSidebarMetrics(float scale) {
        SidebarMetrics m;
        m.scale = scale;
        m.pad = 8.0f * scale;
        // Rows grow with a larger interface font (typography::UiChromeScale).
        const float k = typography::UiChromeScale();
        m.headerH = std::round(36.0f * k) * scale;
        m.itemH = std::round(32.0f * k) * scale;
        m.driveH = std::round(60.0f * k) * scale;
        m.tagH = std::round(26.0f * k) * scale;
        m.itemGap = 2.0f * scale;
        m.groupGap = 16.0f * scale;
        m.trayInner = 8.0f * scale;
        m.trayHeaderH = 22.0f * scale;
        m.trayHelperH = 28.0f * scale;
        m.trayDeckH = 102.0f * scale;
        m.badgeW = 40.0f * scale;
        m.actionW = 72.0f * scale;
        return m;
    }

    // Extra space under the vertical-tabs block; its divider sits mid-gap.
    constexpr float kSidebarTabsDividerGapDip = 8.0f;

    D2D1_RECT_F WorkspacePreviewPaneRect(D2D1_RECT_F bounds, int layout, int pane) {
        const float x = (bounds.left + bounds.right) * 0.5f;
        const float y = (bounds.top + bounds.bottom) * 0.5f;
        if (layout == 1) { if (pane == 0) bounds.right = x; else bounds.left = x; }
        else if (layout == 2) { if (pane == 0) bounds.bottom = y; else bounds.top = y; }
        else if (layout == 3) {
            if (pane == 0) bounds.right = x;
            else { bounds.left = x; if (pane == 1) bounds.bottom = y; else bounds.top = y; }
        } else if (layout >= 4) {
            if (pane % 2 == 0) bounds.right = x; else bounds.left = x;
            if (pane < 2) bounds.bottom = y; else bounds.top = y;
        }
        return bounds;
    }

    D2D1_RECT_F WorkspaceDriftRect(const D2D1_RECT_F& row, float scale) {
        const float inset=std::clamp(row.right-row.left-164.0f*scale,6.0f*scale,46.0f*scale);
        return D2D1::RectF(row.left+inset,row.top+46.0f*scale,row.right-4.0f*scale,row.top+74.0f*scale);
    }

    constexpr float kWorkspaceHintCompactDip = 40.0f;
    constexpr float kWorkspaceHintCardDip = 100.0f;  // the empty card at least; taller when its hint wraps further
    D2D1_RECT_F WorkspaceActionRect(const D2D1_RECT_F& row, float scale, int action) {
        if (action == 4 && row.bottom - row.top < 60.0f * scale)   // compact card: the button alone
            return D2D1::RectF(row.left + 8.0f * scale, row.top + 6.0f * scale, row.right - 8.0f * scale, row.bottom - 6.0f * scale);
        // At the card's foot, under however many lines the hint took.
        if (action == 4) return D2D1::RectF(row.left + 8.0f * scale, row.bottom - 32.0f * scale, row.right - 8.0f * scale, row.bottom - 4.0f * scale);
        if (action >= 2) {
            const auto drift=WorkspaceDriftRect(row,scale);
            const auto button_width=[&](l10n::StringId id) {
                const auto count=l10n::Get(id).size();
                return (count<=3 ? 34.0f : 14.0f+static_cast<float>(count)*6.5f)*scale;
            };
            const float right=drift.right-4.0f*scale-(action==2 ? button_width(l10n::StringId::WorkspaceRestore)+6.0f*scale : 0.0f);
            return D2D1::RectF(right-button_width(action==2 ? l10n::StringId::WorkspaceUpdate : l10n::StringId::WorkspaceRestore),
                drift.top+3.0f*scale,right,drift.bottom-3.0f*scale);
        }
        const float right = row.right - (action == 0 ? 52.0f : 28.0f) * scale;
        return D2D1::RectF((std::max)(row.left, right - 24.0f * scale),
                          row.top + 10.0f * scale, (std::max)(row.left, right),
                          row.top + 34.0f * scale);
    }

    // One-time tips sit in the file list's bottom-right corner, so they never
    // cover the details panel, a right-hand sidebar or the 暂存区; a list too
    // small for the card falls back to the window corner.
    TeachBubbleLayout TeachBubbleIn(const D2D1_RECT_F& window, const D2D1_RECT_F& list, float status_h, float scale) {
        const TeachBubbleLayout in_list = MakeTeachBubbleLayout(list, 0.0f, scale);
        if (in_list.card.right - in_list.card.left >= 200.0f * scale && list.bottom - list.top >= 190.0f * scale)
            return in_list;
        return MakeTeachBubbleLayout(window, status_h, scale);
    }

    // 工作区's empty card: the hint (drawn from 10 DIP down, 24 DIP narrower than
    // the card) takes as many lines as the interface font size, the language and
    // the sidebar width need, then the button. Layout has no text measurer here,
    // so the lines are estimated, erring long: CJK about 1 em a character, Latin
    // about 0.5, a space 0.28, plus slack for whole-word wrapping.
    float WorkspaceHintCardHeight(const SidebarItem& item, const SidebarMetrics& m) {
        const float s = m.scale;
        const float floor_h = kWorkspaceHintCardDip * s;
        if (m.available_width <= 0.0f) return floor_h;
        const float em = 12.0f * typography::UiFontScale() * s;  // the caption ramp
        // The card is indented one level under its 工作区 header.
        const float text_w = m.available_width - (static_cast<float>(item.indent) + 1.0f) * 16.0f * s - 24.0f * s;
        if (text_w <= em) return floor_h;
        float run = 0.0f;
        for (const wchar_t c : item.label) run += c >= 0x2E80 ? em : c == L' ' ? 0.28f * em : 0.5f * em;
        const float lines = (std::max)(1.0f, std::ceil(run * 1.08f / text_w));
        const float h = 10.0f * s + lines * 1.42f * em + 10.0f * s + 32.0f * s;  // text, gap, button and foot
        return (std::max)(floor_h, std::ceil(h));
    }

    float SidebarItemHeight(const SidebarItem& item, const SidebarMetrics& m) {
        if (item.workspace_child_number > 0) return 26.0f * m.scale;
        if (item.workspace_empty) return WorkspaceHintCardHeight(item, m);
        if (item.workspace_index >= 0) return (item.workspace_dirty ? 76.0f : 44.0f) * m.scale;
        if (item.is_drive) return item.drive_compact ? m.itemH : m.driveH;
        if (item.is_tag) return m.tagH;
        return m.itemH;
    }

    int TrayTotalCount(const WindowViewModel& vm) { return vm.tray_deck.total_count; }

    // Staging tray card metrics (DIPs): thumbnail follows the "staging tray
    // icon" setting (32..64), the card adds 10 dip of padding above/below.
    inline float TrayThumbDip(float thumb_dip) {
        return std::clamp(thumb_dip + 2.0f, 40.0f, 66.0f);
    }
    inline float TrayCardHeightDip(float thumb_dip) { return TrayThumbDip(thumb_dip) + 20.0f; }

    // Recent drop destinations: one chip row at the very bottom of the tray
    // panel; the deck and its footer sit in the area above it.
    inline float TrayDestRowH(const TrayDeckView& deck, float scale) {
        return deck.total_count > 0 && !deck.dests.empty() ? 30.0f * scale : 0.0f;
    }
    // Stale-items notice ("⚠ N moved or deleted  [Find] [Remove]") above the chips.
    inline float TrayStaleRowH(const TrayDeckView& deck, float scale) {
        return deck.total_count > 0 && deck.stale_count > 0 ? 28.0f * scale : 0.0f;
    }
    inline float TrayBottomRowsH(const TrayDeckView& deck, float scale) {
        return TrayDestRowH(deck, scale) + TrayStaleRowH(deck, scale);
    }
    inline D2D1_RECT_F TrayDeckArea(const D2D1_RECT_F& panel, const TrayDeckView& deck,
                                    float scale) {
        D2D1_RECT_F r = panel;
        r.bottom -= TrayBottomRowsH(deck, scale);
        return r;
    }
    inline D2D1_RECT_F TrayStaleRowRect(const D2D1_RECT_F& panel, const TrayDeckView& deck,
                                        float scale) {
        const float bottom = panel.bottom - TrayDestRowH(deck, scale) - 8.0f * scale;
        return D2D1::RectF(panel.left + 10.0f * scale, bottom - 22.0f * scale,
                           panel.right - 10.0f * scale, bottom);
    }
    // i = 0 find, 1 remove (right-most).
    inline D2D1_RECT_F TrayStaleButtonRect(const D2D1_RECT_F& panel, const TrayDeckView& deck,
                                           float scale, int i) {
        const D2D1_RECT_F row = TrayStaleRowRect(panel, deck, scale);
        const float w = 52.0f * scale;
        const float right = row.right - (i == 0 ? w + 4.0f * scale : 0.0f);
        return D2D1::RectF(right - w, row.top, right, row.bottom);
    }
    inline D2D1_RECT_F TrayDestChipRect(const D2D1_RECT_F& panel, const TrayDeckView& deck,
                                        float scale, int i) {
        const int n = std::max(1, static_cast<int>(deck.dests.size()));
        const float gap = 6.0f * scale;
        const float left = panel.left + 10.0f * scale;
        const float right = panel.right - 10.0f * scale;
        const float bottom = panel.bottom - 8.0f * scale;
        const float w = std::max(1.0f, (right - left - gap * static_cast<float>(n - 1)) /
                                       static_cast<float>(n));
        const float x = left + static_cast<float>(i) * (w + gap);
        return D2D1::RectF(x, bottom - 24.0f * scale, x + w, bottom);
    }

    // Compare table (two staged files): 5 rows in the card-stack area.
    inline float TrayCompareBoxDip(float thumb_dip) {
        return std::max(TrayCardHeightDip(thumb_dip) + 22.0f, 98.0f);
    }
    struct TrayCompareGeom {
        D2D1_RECT_F box{};
        float label_w = 0.0f, row_h = 0.0f, col_w = 0.0f, scale = 1.0f;
    };
    inline TrayCompareGeom TrayCompareGeometry(const D2D1_RECT_F& deck, float scale,
                                               float thumb_dip) {
        TrayCompareGeom g;
        g.scale = scale;
        const float top = deck.top + 38.0f * scale;
        g.box = D2D1::RectF(deck.left + 10.0f * scale, top, deck.right - 10.0f * scale,
                            top + TrayCompareBoxDip(thumb_dip) * scale);
        g.row_h = std::min(20.0f * scale, (g.box.bottom - g.box.top - 8.0f * scale) / 5.0f);
        g.label_w = 58.0f * scale;
        g.col_w = std::max(0.0f, (g.box.right - 6.0f * scale - (g.box.left + g.label_w)) * 0.5f);
        return g;
    }
    // col -1 = row label, 0/1 = file columns, 2 = both file columns.
    inline D2D1_RECT_F TrayCompareCell(const TrayCompareGeom& g, int row, int col) {
        const float top = g.box.top + 4.0f * g.scale + static_cast<float>(row) * g.row_h;
        const float bottom = top + g.row_h;
        if (col < 0) return D2D1::RectF(g.box.left + 10.0f * g.scale, top, g.box.left + g.label_w, bottom);
        const float l = g.box.left + g.label_w + (col == 1 ? g.col_w : 0.0f);
        const float r = col == 2 ? g.box.right - 6.0f * g.scale : l + g.col_w - 4.0f * g.scale;
        return D2D1::RectF(l, top, r, bottom);
    }

    float ExpandedTrayHeight(const WindowViewModel& vm, const SidebarMetrics& m) {
        if (vm.tray_deck.hidden) return 0.0f;
        // Shelf redesign: the runtime springs the height between the layers
        // (down to 0 when the empty tray hides itself).
        return std::max(vm.tray_deck.hide_empty ? 0.0f : 40.0f, vm.tray_deck.height_dip) * m.scale;
    }

    // Space under the places list: the tray plus its padding. The padding
    // shrinks with a hiding tray so the list grows into the freed space.
    float TrayGap(float tray_h, const SidebarMetrics& m) {
        return m.pad * std::clamp(tray_h / (12.0f * m.scale), 0.0f, 1.0f);
    }

    // The open tray may cover the sidebar up to 20 dip from its top; the
    // other layers keep at least half of it for places.
    float TrayHeightCap(const WindowViewModel& vm, const D2D1_RECT_F& sb, float scale) {
        const auto open = static_cast<int>(TrayStage::Open);
        const bool open_like = vm.tray_deck.stage == open || vm.tray_deck.prev_stage == open;
        const float h = sb.bottom - sb.top;
        return std::max(40.0f * scale, open_like ? h - 20.0f * scale : h * 0.52f);
    }

    struct SidebarFavoritesLayout {
        D2D1_RECT_F viewport{}, clip{};
        glass::ScrollbarSpec bar{};
    };

    struct SidebarSpace {
        float other = 0;
        float starred = 0;

        float FavoriteViewport(const SidebarMetrics& m, float available) const {
            const float pitch = m.itemH + m.itemGap;
            // On crowded windows keep a usable nested list. Otherwise spend
            // the space left after all visible sections, not a fixed row cap.
            const float compact = std::clamp(available * 0.40f, pitch, 6.0f * pitch);
            return std::min(starred, std::max(compact, available - other));
        }
    };

    SidebarSpace MeasureSidebarSpace(const WindowViewModel& vm, const SidebarMetrics& m) {
        SidebarSpace space{2.0f * m.pad, 0.0f};
        for (const auto& group : vm.sidebar) {
            if (group.hidden) continue;
            if (group.items.empty() && group.add_action == SidebarAddAction::None) continue;
            // A header-less section (the starred root) is its own first row: it
            // has nothing to fold, so it never carries the header height.
            const bool has_header = !group.header.empty();
            if (has_header) space.other += m.headerH + 4.0f * m.scale;
            if (!has_header || !group.collapsed) {
                for (const auto& item : group.items) {
                    const float pitch = SidebarItemHeight(item, m) + m.itemGap;
                    if (item.starred_child) space.starred += pitch;
                    else space.other += pitch;
                }
                space.other += m.groupGap - m.itemGap;
            }
            // Same extra gap LayoutSidebar leaves under the vertical-tabs well.
            if (group.tabs_section) space.other += kSidebarTabsDividerGapDip * m.scale;
        }
        return space;
    }

    // on_right (侧边栏位置 右侧): the bar hugs the sidebar's inner (left) edge;
    // at the outer edge it would sit under the window's resize border.
    glass::ScrollbarSpec SidebarScrollbarSpec(const WindowViewModel& vm,
                                               const D2D1_RECT_F& sb, float scale, bool on_right = false) {
        SidebarMetrics m = MakeSidebarMetrics(scale);
        m.available_width = sb.right - sb.left - 2.0f * m.pad;
        const float tray_height = std::min(ExpandedTrayHeight(vm, m), TrayHeightCap(vm, sb, scale));
        const float bottom = std::max(sb.top, sb.bottom - tray_height - 2.0f * TrayGap(tray_height, m));
        glass::ScrollbarSpec bar;
        bar.viewport = on_right ? D2D1::RectF(sb.left + 2.0f * scale, sb.top, sb.left + 12.0f * scale, bottom)
                                : D2D1::RectF(sb.right - 12.0f * scale, sb.top, sb.right - 2.0f * scale, bottom);
        bar.viewport_extent = bottom - sb.top;
        const auto space = MeasureSidebarSpace(vm, m);
        bar.content_extent = space.other + space.FavoriteViewport(m, bar.viewport_extent);
        bar.offset = std::clamp(vm.sidebar_scroll, 0.0f,
            std::max(0.0f, bar.content_extent - bar.viewport_extent));
        bar.expand_progress = vm.sidebar_scrollbar_expand;
        bar.opacity = vm.sidebar_scrollbar_opacity;
        bar.enabled = !SidebarRailLayout(sb.right - sb.left, scale);
        return bar;
    }

    void LayoutSidebar(const WindowViewModel& vm, const D2D1_RECT_F& sb, float scale,
                       std::vector<SidebarSlot>& out,
                       std::vector<SidebarGroupBand>* bands = nullptr,
                       SidebarFavoritesLayout* favorites = nullptr) {
        out.clear();
        if (favorites) *favorites = {};
        const float width = sb.right - sb.left;
        const bool compact = SidebarRailLayout(width, scale);
        SidebarMetrics m = MakeSidebarMetrics(scale);
        m.available_width = sb.right - sb.left - 2.0f * m.pad;

        if (compact) {
            // Cells are placed from sb's own edges: a right-hand rail sits at
            // the window's right edge, not at x = 0.
            const float rowH = 38.0f * scale;
            const bool tray_gone = vm.tray_deck.hidden || (vm.tray_deck.hide_empty && vm.tray_deck.height_dip < 20.0f);
            const float trayH = tray_gone ? 0.0f : 44.0f * scale;
            float y = sb.top;
            int run = 0;
            for (int g = 0; g < static_cast<int>(vm.sidebar.size()); ++g) {
                const auto& group = vm.sidebar[g];
                if (group.hidden) continue;
                // Empty sections stay invisible, exactly as in the wide layout.
                if (group.items.empty() && group.add_action == SidebarAddAction::None) continue;
                // Header-less sections (starred root, OneDrive accounts) are
                // their own rows and cannot fold; every other section gets a
                // short title row (shorter than an icon row) that folds and
                // unfolds it, so the section boundaries read at a glance. A
                // folded section adds one icon row standing in for its rows.
                if (!group.header.empty()) {
                    const float headH = 22.0f * scale;
                    const float gap = out.empty() ? 0.0f : 4.0f * scale;
                    if (y + gap + headH > sb.bottom - trayH) break;
                    y += gap;
                    SidebarSlot slot;
                    slot.kind = SidebarSlot::Rail;
                    slot.rc = D2D1::RectF(sb.left + 4.0f * scale, y, sb.right - 4.0f * scale, y + headH);
                    slot.group = g;
                    slot.item = -1;
                    slot.sub = 0;
                    slot.run = run++;
                    out.push_back(slot);
                    y += headH;
                    if (group.collapsed) {
                        bool tag_section = false;
                        for (const auto& it : group.items) {
                            if (it.is_tag) { tag_section = true; break; }
                        }
                        const float foldH = tag_section ? 32.0f * scale : rowH;
                        if (y + foldH > sb.bottom - trayH) break;
                        SidebarSlot fold = slot;
                        fold.sub = 1;
                        fold.rc = D2D1::RectF(sb.left + 4.0f * scale, y, sb.right - 4.0f * scale, y + foldH);
                        fold.run = run++;
                        out.push_back(fold);
                        y += foldH;
                        continue;
                    }
                }
                for (int i = 0; i < static_cast<int>(group.items.size()); ++i) {
                    if (group.items[i].starred_child) continue;
                    // Tags are a colored dot each, so their rail rows are shorter.
                    const float itemH = group.items[i].is_tag ? std::round(32.0f * typography::UiChromeScale()) * scale : rowH;
                    if (y + itemH > sb.bottom - trayH) {
                        if (group.items[i].is_tag) {
                            // The last fitting tag row becomes "+N" for the rest.
                            int rest = static_cast<int>(group.items.size()) - i;
                            if (!out.empty() && out.back().kind == SidebarSlot::Tag &&
                                out.back().group == g) {
                                out.back().kind = SidebarSlot::RailMore;
                                out.back().batch = rest + 1;
                            } else if (y + 26.0f * scale <= sb.bottom - trayH) {
                                SidebarSlot more;
                                more.kind = SidebarSlot::RailMore;
                                more.rc = D2D1::RectF(sb.left + 4.0f * scale, y, sb.right - 4.0f * scale,
                                                      y + 26.0f * scale);
                                more.group = g;
                                more.batch = rest;
                                out.push_back(more);
                            }
                        }
                        break;
                    }
                    SidebarSlot slot;
                    slot.kind = group.items[i].is_drive ? SidebarSlot::Drive
                              : group.items[i].is_tag ? SidebarSlot::Tag : SidebarSlot::Item;
                    slot.rc = D2D1::RectF(sb.left + 4.0f * scale, y, sb.right - 4.0f * scale, y + itemH);
                    slot.group = g;
                    slot.item = i;
                    slot.run = run++;
                    out.push_back(slot);
                    y += itemH;
                }
            }
            SidebarSlot tray;
            tray.kind = SidebarSlot::TrayPanel;
            tray.rc = D2D1::RectF(sb.left + 4.0f * scale, sb.bottom - trayH,
                                  sb.right - 4.0f * scale, sb.bottom - 4.0f * scale);
            if (!tray_gone) out.push_back(tray);
            return;
        }

        float trayH = ExpandedTrayHeight(vm, m);
        trayH = std::min(trayH, TrayHeightCap(vm, sb, scale));
        const float trayGap = TrayGap(trayH, m);
        const float trayTop = sb.bottom - trayGap - trayH;
        const float contentBottom = trayTop - trayGap;
        const float innerL = sb.left + m.pad;
        const float innerR = sb.right - m.pad;

        float y = sb.top + m.pad - std::max(0.0f, vm.sidebar_scroll);
        int run = 0;
        for (int g = 0; g < static_cast<int>(vm.sidebar.size()); ++g) {
            const auto& group = vm.sidebar[g];
            if (group.hidden) continue;
            if (group.items.empty() && group.add_action == SidebarAddAction::None) continue;
            if (y >= contentBottom) break;
            const float band_top = y;
            // Sections without a header (the starred root) show their rows
            // directly and cannot be folded as a whole.
            const bool has_header = !group.header.empty();
            if (has_header) {
                SidebarSlot header;
                header.kind = SidebarSlot::Header;
                header.rc = D2D1::RectF(innerL, y, innerR, y + m.headerH);
                header.group = g;
                header.content_bottom = contentBottom;
                if (header.rc.bottom > sb.top && header.rc.top < contentBottom)
                    out.push_back(header);
                y += m.headerH + 4.0f * scale;
            }
            if (has_header && group.collapsed) {
                if (group.tabs_section) y += kSidebarTabsDividerGapDip * scale;
                if (bands) bands->push_back(
                    { g, band_top, std::min(y + m.groupGap - m.itemGap, contentBottom) });
                continue;
            }
            for (int i = 0; i < static_cast<int>(group.items.size()); ++i) {
                const auto& item = group.items[i];
                const float h = SidebarItemHeight(item, m);
                if (y >= contentBottom) break;
                if (item.starred_child) {
                    int end = i;
                    float total = 0.0f;
                    while (end < static_cast<int>(group.items.size()) && group.items[end].starred_child)
                        total += SidebarItemHeight(group.items[end++], m) + m.itemGap;
                    const auto space = MeasureSidebarSpace(vm, m);
                    const float visible = std::min(total, space.FavoriteViewport(m, contentBottom - sb.top));
                    const float max_scroll = total - visible;
                    const float offset = std::clamp(vm.sidebar_favorites_scroll, 0.0f, max_scroll);
                    const float bottom = y + visible;
                    const auto viewport = D2D1::RectF(innerL, y, innerR, bottom);
                    const auto clip = D2D1::RectF(innerL, std::max(y, sb.top), innerR,
                                                  std::min(bottom, contentBottom));
                    if (favorites) {
                        favorites->viewport = viewport;
                        favorites->clip = clip;
                        auto& bar = favorites->bar;
                        bar.viewport = D2D1::RectF(innerR - 12.0f * scale, y, innerR - 1.0f * scale, bottom);
                        bar.viewport_extent = visible;
                        bar.content_extent = total;
                        bar.offset = offset;
                        bar.enabled = max_scroll > 0.0f;
                        bar.expand_progress = vm.sidebar_favorites_scrollbar_dragging ||
                            (vm.hover_region == static_cast<int>(HitTestResult::Scrollbar) &&
                             vm.hover_sub_index == kSidebarFavoritesScrollbar) ? 1.0f : 0.0f;
                    }
                    float row_y = y - offset;
                    for (; i < end; ++i) {
                        const auto& row = group.items[i];
                        const float height = SidebarItemHeight(row, m);
                        SidebarSlot slot;
                        slot.kind = SidebarSlot::Item;
                        slot.group = g;
                        slot.item = i;
                        slot.run = run++;
                        slot.rc = D2D1::RectF(innerL + (row.indent + (has_header ? 1 : 0)) * 16.0f * scale,
                                              row_y, innerR - (max_scroll > 0.0f ? 13.0f * scale : 0.0f),
                                              row_y + height);
                        slot.clip = clip;
                        slot.content_bottom = contentBottom;
                        if (clip.bottom > clip.top && slot.rc.bottom > clip.top && slot.rc.top < clip.bottom)
                            out.push_back(slot);
                        row_y += height + m.itemGap;
                    }
                    --i;
                    y = bottom;
                    continue;
                }
                SidebarSlot slot;
                slot.kind = item.is_drive && !item.drive_compact ? SidebarSlot::Drive
                          : item.is_tag ? SidebarSlot::Tag : SidebarSlot::Item;
                const int depth = item.indent + (has_header ? 1 : 0);
                // The empty 工作区 card would run under the 暂存区 tray: keep just
                // its button, so nothing is cut (WorkspaceActionRect follows);
                // with no room even for that it waits until the list scrolls
                // (the header's + does the same thing).
                const float h_row = item.workspace_empty && y + h > contentBottom
                    ? kWorkspaceHintCompactDip * scale : h;
                if (item.workspace_empty && y + h_row > contentBottom) {
                    ++run;
                    y += h_row + m.itemGap;
                    continue;
                }
                slot.rc = D2D1::RectF(innerL + depth * 16.0f * scale, y, innerR, y + h_row);
                slot.group = g;
                slot.item = i;
                slot.run = run++;
                slot.content_bottom = contentBottom;
                if (slot.rc.bottom > sb.top && slot.rc.top < contentBottom)
                    out.push_back(slot);
                y += h_row + m.itemGap;
            }
            y += m.groupGap - m.itemGap;
            if (group.tabs_section) y += kSidebarTabsDividerGapDip * scale;
            if (bands) bands->push_back({ g, band_top, std::min(y, contentBottom) });
        }

        if (vm.tray_deck.hidden || trayH < 1.0f * scale) return;
        SidebarSlot tray;
        tray.kind = SidebarSlot::TrayPanel;
        tray.rc = D2D1::RectF(innerL, trayTop, innerR, sb.bottom - trayGap);
        out.push_back(tray);

    }

    // Staging tray shelf: every interactive rect
    // of the three layers, shared by drawing and hit-testing. Layers anchor
    // to the panel top, so a growing panel reveals them from the top down.
    // Sidebar v3 (pulse_staging_tray_v3): the tray is a 5 dip padded slot
    // holding one widget: the 32 dip hint strip, the drop layer, the compact
    // two-row card, or the 32 dip "floating on the desktop" strip.
    struct TrayShelfGeom {
        float s = 1.0f;
        D2D1_RECT_F panel{};
        // Strip (empty) and the floated placeholder share the 32 dip box.
        D2D1_RECT_F strip_box{}, strip_icon{}, strip_hint{}, strip_kbd{};
        D2D1_RECT_F strip_clip{};        // 剪贴板 N 项 · 收入 (replaces the kbd chip)
        D2D1_RECT_F float_dot{}, float_text{}, float_dock{};
        // Drop layer: dashed box, halves (0 copy, 1 move), shelf chip row.
        D2D1_RECT_F drop_box{}, drop_chip_row{};
        D2D1_RECT_F half[2]{};
        std::vector<D2D1_RECT_F> drop_chips;
        std::vector<int> drop_chip_target;  // 10 + shelf index, 2 = ＋ 新架
        // Compact card.
        D2D1_RECT_F clip_row{};          // 剪贴板里有 N 项 row above the card
        D2D1_RECT_F card{}, fan{}, meta{};
        float meta_right_hot = 0.0f;     // meta right edge while the hover actions show
        D2D1_RECT_F expand{}, popout{}, clear{};
        D2D1_RECT_F split{}, go{}, dd{};
    };

    // measure(text, small): width of text in the small (hint, chip) format
    // or the bold title format.
    template <class Measure>
    TrayShelfGeom TrayShelfGeometry(const TrayDeckView& deck, const D2D1_RECT_F& panel,
                                    float s, Measure&& measure) {
        TrayShelfGeom g;
        g.s = s;
        g.panel = panel;
        const float L = panel.left + 5.0f * s;
        const float R = std::max(L + 40.0f * s, panel.right - 5.0f * s);
        const float top = panel.top + 5.0f * s;

        // Hint strip / floated strip: 32 tall, padding 0 9, gap 7.
        {
            g.strip_box = D2D1::RectF(L, top, R, top + 32.0f * s);
            const float cy = top + 16.0f * s;
            g.strip_icon = D2D1::RectF(L + 9.0f * s, cy - 7.5f * s, L + 24.0f * s, cy + 7.5f * s);
            float right = R - 9.0f * s;
            if (deck.clip_count > 0) {
                std::wstring label = pulse::l10n::Get(pulse::l10n::StringId::TrayClipStrip);
                if (size_t at = label.find(L"{n}"); at != std::wstring::npos)
                    label.replace(at, 3, std::to_wstring(deck.clip_count));
                const float w = std::min(R - 4.0f * s - g.strip_icon.right - 8.0f * s,
                                         38.0f * s + measure(label, false) * (11.5f / 13.0f));
                g.strip_clip = D2D1::RectF(R - 4.0f * s - w, cy - 12.0f * s, R - 4.0f * s, cy + 12.0f * s);
                right = g.strip_clip.left - 6.0f * s;
            } else {
                const float kbd_w = measure(pulse::l10n::Get(pulse::l10n::StringId::TrayStripKbd), true) *
                                    (10.5f / 12.0f) + 12.0f * s;
                const float hint_w = measure(pulse::l10n::Get(pulse::l10n::StringId::TrayStripDropHere), true) *
                                     (11.5f / 12.0f);
                // The keycap yields to the hint on a narrow sidebar.
                if (g.strip_icon.right + 7.0f * s + hint_w + 8.0f * s + kbd_w <= right) {
                    g.strip_kbd = D2D1::RectF(right - kbd_w, cy - 9.0f * s, right, cy + 9.0f * s);
                    right = g.strip_kbd.left - 6.0f * s;
                }
            }
            g.strip_hint = D2D1::RectF(g.strip_icon.right + 7.0f * s, cy - 9.0f * s,
                                       std::max(g.strip_icon.right + 7.0f * s, right), cy + 9.0f * s);
            g.float_dot = D2D1::RectF(L + 9.0f * s, cy - 3.5f * s, L + 16.0f * s, cy + 3.5f * s);
            g.float_dock = D2D1::RectF(R - 28.0f * s, cy - 12.0f * s, R - 4.0f * s, cy + 12.0f * s);
            g.float_text = D2D1::RectF(g.float_dot.right + 7.0f * s, cy - 9.0f * s,
                                       std::max(g.float_dot.right + 7.0f * s, g.float_dock.left - 4.0f * s),
                                       cy + 9.0f * s);
        }
        // Drop layer: halves 56, then the shelf chips (other shelves + ＋ 新架).
        {
            const float bottom = std::max(top + 56.0f * s, panel.bottom - 5.0f * s);
            g.drop_box = D2D1::RectF(L, top, R, bottom);
            float halves_bottom = bottom;
            if (!deck.shelves.empty() && bottom - top >= 80.0f * s) {
                g.drop_chip_row = D2D1::RectF(L, bottom - 26.0f * s, R, bottom);
                halves_bottom = g.drop_chip_row.top;
                const float cy = (g.drop_chip_row.top + g.drop_chip_row.bottom) * 0.5f;
                const auto chip_w = [&](const std::wstring& label, float lead) {
                    return std::min(88.0f * s, 5.0f * s + lead + 4.0f * s +
                                    measure(label, true) * (10.5f / 12.0f) + 7.0f * s);
                };
                const std::wstring add = pulse::l10n::Get(pulse::l10n::StringId::ShelfDropNewChip);
                const float add_w = chip_w(add, 0.0f);
                float x = L + 6.0f * s;
                const float limit = R - 6.0f * s - add_w - 4.0f * s;
                for (size_t i = 0; i < deck.shelves.size(); ++i) {
                    const auto& shelf = deck.shelves[i];
                    if (shelf.id == deck.active_shelf_id) continue;
                    float w = chip_w(shelf.name, 6.0f * s);
                    if (x + w > limit) {
                        if (limit - x < 40.0f * s) break;
                        w = limit - x;
                    }
                    g.drop_chips.push_back(D2D1::RectF(x, cy - 9.0f * s, x + w, cy + 9.0f * s));
                    g.drop_chip_target.push_back(10 + static_cast<int>(i));
                    x += w + 4.0f * s;
                }
                g.drop_chips.push_back(D2D1::RectF(x, cy - 9.0f * s, std::min(R - 6.0f * s, x + add_w), cy + 9.0f * s));
                g.drop_chip_target.push_back(2);
            }
            const float mid = (L + R) * 0.5f;
            g.half[0] = D2D1::RectF(L, top, mid, halves_bottom);
            g.half[1] = D2D1::RectF(mid, top, R, halves_bottom);
        }
        // Compact card: padding 7 7 7 8; row1 38 (stack 44, meta, actions),
        // gap 6, row2 30 (release + ▾ 30).
        {
            float y = top;
            if (deck.clip_count > 0) {
                g.clip_row = D2D1::RectF(L, y, R, y + 26.0f * s);
                y += 30.0f * s;
            }
            g.card = D2D1::RectF(L, y, R, y + 88.0f * s);
            const float il = g.card.left + 8.0f * s, ir = g.card.right - 7.0f * s;
            const float r1 = g.card.top + 7.0f * s;
            g.fan = D2D1::RectF(il, r1, il + 44.0f * s, r1 + 38.0f * s);
            g.clear = D2D1::RectF(ir + 2.0f * s - 24.0f * s, r1 - 1.0f * s, ir + 2.0f * s, r1 + 23.0f * s);
            g.popout = D2D1::RectF(g.clear.left - 24.0f * s, g.clear.top, g.clear.left, g.clear.bottom);
            g.expand = D2D1::RectF(g.popout.left - 24.0f * s, g.clear.top, g.popout.left, g.clear.bottom);
            g.meta = D2D1::RectF(g.fan.right + 8.0f * s, r1, std::max(g.fan.right + 8.0f * s, g.clear.left - 2.0f * s),
                                 r1 + 38.0f * s);
            g.meta_right_hot = std::max(g.meta.left, g.expand.left - 2.0f * s);
            const float r2 = r1 + 38.0f * s + 6.0f * s;
            g.split = D2D1::RectF(il, r2, ir, r2 + 30.0f * s);
            g.dd = D2D1::RectF(g.split.right - 30.0f * s, g.split.top, g.split.right, g.split.bottom);
            g.go = D2D1::RectF(g.split.left, g.split.top, g.dd.left, g.split.bottom);
        }
        return g;
    }

    // Open view: header 47, filter chips 34,
    // grouped list, footer 80 (selection line + split button).
    struct TrayOpenGeom {
        D2D1_RECT_F title{}, count{}, collapse{};
        std::vector<D2D1_RECT_F> filters;
        std::vector<int> filter_id;
        D2D1_RECT_F list{};                  // clip of the scrolling rows
        std::vector<D2D1_RECT_F> rows;       // per deck.open_rows
        std::vector<D2D1_RECT_F> heads;      // source header above the row (empty: none)
        std::vector<D2D1_RECT_F> head_open;  // 打开 › on that header
        float content_h = 0.0f;              // rows + headers, unscrolled
        D2D1_RECT_F footer{}, selinfo{}, none_link{}, cmp{};
        D2D1_RECT_F split{}, go{}, dd{};
    };
    // measure(text, compact): 12 px regular (compact) or 13 px bold.
    template <class Measure>
    TrayOpenGeom TrayOpenGeometry(const TrayDeckView& d, const D2D1_RECT_F& panel, float s,
                                  Measure&& measure) {
        using pulse::l10n::StringId;
        TrayOpenGeom g;
        const float L = panel.left, R = panel.right, top = panel.top;
        // .oh: padding 11 10 6 14; 14 px bold title, 12 px count, collapse ib 30.
        const float cy = top + 26.0f * s;
        const std::wstring title = pulse::l10n::Get(StringId::TrayShelfTitle);
        const float tw = measure(title, false) * (14.0f / 13.0f) + 1.0f * s;
        g.title = D2D1::RectF(L + 14.0f * s, cy - 10.0f * s, L + 14.0f * s + tw, cy + 10.0f * s);
        g.collapse = D2D1::RectF(R - 10.0f * s - 30.0f * s, cy - 15.0f * s, R - 10.0f * s, cy + 15.0f * s);
        g.count = D2D1::RectF(g.title.right + 8.0f * s, cy - 10.0f * s,
                              std::max(g.title.right + 8.0f * s, g.collapse.left - 8.0f * s), cy + 10.0f * s);
        // .flt: padding 2 12 8; chips h24, padding 0 10, gap 5, 11.5 px.
        {
            const StringId names[4] = {StringId::TrayFilterAll, StringId::TrayFilterImages,
                                       StringId::TrayFilterDocs, StringId::TrayFilterOther};
            float x = L + 12.0f * s;
            const float y = top + 49.0f * s;
            // Narrow sidebars squeeze the chip padding (20 -> 10) before
            // dropping a chip.
            float text_w[4] = {};
            float need = 0.0f;
            int shown = 0;
            for (int f = 0; f < 4; ++f) {
                if (f > 0 && d.filter_counts[f] == 0) continue;
                text_w[f] = measure(pulse::l10n::Get(names[f]) + L" " + std::to_wstring(d.filter_counts[f]), true) *
                            (11.5f / 12.0f) + (d.filter == f ? 4.0f * s : 0.0f);
                need += text_w[f];
                ++shown;
            }
            const float avail = (R - 8.0f * s) - x - 5.0f * s * static_cast<float>(std::max(0, shown - 1));
            const float pad = shown > 0 ? std::clamp((avail - need) / static_cast<float>(shown), 10.0f * s, 20.0f * s)
                                        : 20.0f * s;
            for (int f = 0; f < 4; ++f) {
                if (f > 0 && d.filter_counts[f] == 0) continue;
                const float w = text_w[f] + pad;
                if (x + w > R - 8.0f * s + 0.5f) break;
                g.filters.push_back(D2D1::RectF(x, y, x + w, y + 24.0f * s));
                g.filter_id.push_back(f);
                x += w + 5.0f * s;
            }
        }
        // .of: border-top, padding 9 10 11; selinfo 18, gap 8, split 34.
        g.footer = D2D1::RectF(L, std::max(top + 120.0f * s, panel.bottom - 80.0f * s), R, panel.bottom);
        const float fy = g.footer.top + 9.0f * s;
        g.selinfo = D2D1::RectF(L + 10.0f * s, fy, R - 10.0f * s, fy + 18.0f * s);
        if (d.checked > 0) {
            std::wstring prefix = pulse::l10n::Get(StringId::TraySelectedFormat);
            if (size_t at = prefix.find(L"{n}"); at != std::wstring::npos) prefix.replace(at, 3, std::to_wstring(d.checked));
            prefix += L" \u00B7 ";
            const float px = g.selinfo.left + measure(prefix, true) * (11.5f / 12.0f);
            const float lw = measure(pulse::l10n::Get(StringId::Cancel), true) * (11.5f / 12.0f) + 2.0f * s;
            g.none_link = D2D1::RectF(px, fy - 2.0f * s, px + lw, fy + 20.0f * s);
        }
        if (d.checked == 2) {
            const float w = measure(pulse::l10n::Get(StringId::TrayCompareThese), true) * (11.5f / 12.0f) + 18.0f * s;
            g.cmp = D2D1::RectF(g.selinfo.right - w, fy, g.selinfo.right, fy + 18.0f * s);
        }
        const float sy = fy + 18.0f * s + 8.0f * s;
        g.split = D2D1::RectF(L + 10.0f * s, sy, R - 10.0f * s, sy + 34.0f * s);
        g.dd = D2D1::RectF(g.split.right - 30.0f * s, g.split.top, g.split.right, g.split.bottom);
        g.go = D2D1::RectF(g.split.left, g.split.top, g.dd.left, g.split.bottom);
        // .ol: padding 0 8; .og header 27 (padding 8 6 4), .oi rows 36.
        g.list = D2D1::RectF(L, top + 81.0f * s, R, g.footer.top);
        float y = g.list.top - d.open_scroll * s;
        const float y0 = y;
        g.rows.reserve(d.open_rows.size());
        for (const TrayOpenRow& row : d.open_rows) {
            const float k = row.out_t > 0.0f ? std::max(0.0f, 1.0f - row.out_t) : 1.0f;
            if (row.group_start) {
                g.heads.push_back(D2D1::RectF(L + 8.0f * s, y, R - 8.0f * s, y + 27.0f * s));
                const float ow = measure(pulse::l10n::Get(StringId::TrayGroupOpen), true) * (11.0f / 12.0f) + 4.0f * s;
                g.head_open.push_back(D2D1::RectF(R - 14.0f * s - ow, y + 6.0f * s, R - 12.0f * s, y + 25.0f * s));
                y += 27.0f * s;
            } else {
                g.heads.push_back(D2D1::RectF());
                g.head_open.push_back(D2D1::RectF());
            }
            g.rows.push_back(D2D1::RectF(L + 8.0f * s, y, R - 8.0f * s, y + 36.0f * s * k));
            y += 36.0f * s * k;
        }
        g.content_h = (y - y0) / s + 8.0f;
        return g;
    }

    // Compare card (#cmp): 380 wide, right of the sidebar, bottom near the
    // tray footer. Rows: header, 位置, 修改, 大小 (grid 64 / 1fr / 1fr).
    struct TrayCardGeom {
        D2D1_RECT_F box{}, title{}, close{}, res{};
        float row_y[4]{};
        float row_h = 0.0f, label_l = 0.0f, col_l[2]{}, col_w = 0.0f;
    };
    inline TrayCardGeom TrayCompareCardGeometry(const D2D1_RECT_F& panel, float s, float window_right) {
        TrayCardGeom g;
        const float w = 380.0f * s, h = 196.0f * s;
        float left = panel.right + 18.0f * s;
        if (left + w > window_right - 8.0f * s) left = std::max(panel.left, window_right - 8.0f * s - w);
        const float bottom = panel.bottom - 44.0f * s;
        g.box = D2D1::RectF(left, bottom - h, left + w, bottom);
        const float L = g.box.left + 16.0f * s, R = g.box.right - 16.0f * s;
        g.title = D2D1::RectF(L, g.box.top + 14.0f * s, R - 26.0f * s, g.box.top + 32.0f * s);
        g.close = D2D1::RectF(R - 22.0f * s, g.box.top + 11.0f * s, R + 2.0f * s, g.box.top + 35.0f * s);
        g.row_h = 18.0f * s;
        float y = g.title.bottom + 10.0f * s;
        for (int i = 0; i < 4; ++i) {
            g.row_y[i] = y;
            y += (i == 0 ? 20.0f : 18.0f) * s + 6.0f * s;
        }
        g.label_l = L;
        g.col_w = std::max(0.0f, (R - L - 84.0f * s) * 0.5f);
        g.col_l[0] = L + 74.0f * s;
        g.col_l[1] = g.col_l[0] + g.col_w + 10.0f * s;
        g.res = D2D1::RectF(L, y + 6.0f * s, R, y + 6.0f * s + 34.0f * s);
        return g;
    }

    bool RectContains(const D2D1_RECT_F& rc, float x, float y) {
        return x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom;
    }

    float ChangeBannerLayout(const PaneViewModel& pane, float width, float scale,
                             Compositor* compositor, ComPtr<IDWriteTextLayout>& layout) {
        std::wstring text = pane.banner_message;
        if (!pane.change_status_text.empty()) {
            if (!text.empty()) text += L"\n";
            text += pane.change_status_text;
        }
        if (text.empty()) return 0.0f;
        if (!compositor || !compositor->DwriteFactory()) return 36 * scale;
        if (FAILED(compositor->DwriteFactory()->CreateTextLayout(text.c_str(),
            static_cast<UINT32>(text.size()), compositor->SmallFormat(),
            std::max(1.0f, width - 32 * scale), 10000 * scale, &layout))) return 36 * scale;
        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        return std::max(36 * scale, metrics.height + 16 * scale);
    }

    std::wstring PaneBannerActionLabel(PaneBannerAction action) {
        using I = pulse::l10n::StringId;
        switch (action) {
        case PaneBannerAction::Retry: return pulse::l10n::Get(I::IntegrationRetry);
        case PaneBannerAction::GoUp: return pulse::l10n::Get(I::BannerGoUp);
        case PaneBannerAction::Reconnect: return pulse::l10n::Get(I::BannerReconnect);
        case PaneBannerAction::Unlock: return pulse::l10n::Get(I::BannerUnlock);
        case PaneBannerAction::Refresh: return pulse::l10n::Get(I::Refresh);
        case PaneBannerAction::ManageIndex: return pulse::l10n::Get(I::ContentManageShort);
        case PaneBannerAction::AddNetworkIndex: return pulse::l10n::Get(I::NetworkLiveAdd);
        case PaneBannerAction::OpenNativeFolder: return pulse::l10n::Get(I::OpenDeniedFolderNative);
        case PaneBannerAction::NetworkSettings: return pulse::l10n::Get(I::Settings);
        case PaneBannerAction::LanRescan: return pulse::l10n::Get(I::HintActLanRescan);
        case PaneBannerAction::DupCancel: return pulse::l10n::Get(I::Cancel);
        default: return {};
        }
    }

    // NavigationView's selection drop: a short column of accent liquid with a
    // bright rim on the left edge of a selected glass pill. `lead` (px) is how
    // far the row the pill glides to lies ahead; the drop stretches toward it.
    inline void DrawNavSelectionDrop(ID2D1DeviceContext* dc, const D2D1_RECT_F& pill, float lead,
                                     const D2D1_COLOR_F& accent, bool dark, float scale,
                                     float inset = 5.0f, float width = 4.0f) {
        if (!dc || pill.bottom <= pill.top || pill.right <= pill.left) return;
        const float cur = (pill.top + pill.bottom) * 0.5f;
        lead = std::clamp(lead, -36.0f * scale, 36.0f * scale);
        const float half = (std::min)(8.0f * scale, (pill.bottom - pill.top) * 0.22f);
        const float top = (std::min)(cur, cur + lead) - half, bottom = (std::max)(cur, cur + lead) + half;
        const float w = width * scale, x = pill.left + inset * scale, ring = 1.5f * scale;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
        if (FAILED(dc->CreateSolidColorBrush(dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f)
                                                  : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), &brush)) || !brush) return;
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x - ring, top - ring, x + w + ring, bottom + ring),
                                                   w * 0.5f + ring, w * 0.5f + ring), brush.Get());
        brush->SetColor(accent);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, top, x + w, bottom), w * 0.5f, w * 0.5f), brush.Get());
    }

    // The strip takes a second line when its message does not fit beside the
    // title and the buttons; measured with the window font, a little generously.
    bool PaneBannerTwoLine(const PaneViewModel& pane, float width, float scale, Compositor* compositor) {
        if (pane.is_changes || pane.compare_active || pane.banner_message.empty() || !compositor) return false;
        IDWriteTextFormat* const format = compositor->TextFormat();
        if (!format) return false;
        const auto measure = [&](std::wstring_view text) {
            return text.empty() ? 0.0f : typography::MeasureLine(compositor, format, text);
        };
        float room = width - 16 * scale - (12 + 16 + 8 + 4) * scale;
        bool any = false;
        for (int i = 0; i < 2; ++i) {
            const PaneBannerAction action = pane.banner_actions[i];
            if (action == PaneBannerAction::None) continue;
            const std::wstring& own = pane.banner_action_labels[i];
            room -= measure(own.empty() ? PaneBannerActionLabel(action) : own) * 1.06f + 20 * scale;
            any = true;
        }
        if (any) room -= 6 * scale;
        if (pane.banner_dismissible) room -= 28 * scale;
        const float need = measure(pane.banner_title) * 1.06f + 10 * scale + measure(pane.banner_message);
        return need > room;
    }

    float PaneBannerHeight(const PaneViewModel& pane, float width, float scale, Compositor* compositor) {
        if (!pane.is_changes) return pane.banner_message.empty() ? 0.0f
            : (PaneBannerTwoLine(pane, width, scale, compositor) ? 54 * scale : 36 * scale);
        ComPtr<IDWriteTextLayout> layout;
        return ChangeBannerLayout(pane, width, scale, compositor, layout);
    }

    // The strip above a file list: what it shows and where its buttons go.
    // The InfoBar spec views the labels, so fill it in place and keep it alive.
    struct PaneBannerParts {
        std::wstring labels[2];
        HitTestResult::Region regions[2] = {HitTestResult::None, HitTestResult::None};
        int indices[2] = {-1, -1};
        glass::InfoBarSpec bar{};
    };

    void BuildPaneBanner(const PaneViewModel& pane, const D2D1_RECT_F& bounds, int pane_index,
                         PaneBannerParts& out) {
        out.bar.bounds = bounds;
        out.bar.kind = static_cast<glass::InfoBarKind>(std::clamp(pane.banner_kind, 0, 4));
        out.bar.show_close = false;
        if (pane.compare_active && !pane.is_content_search) {
            // Counts are drawn as colored chips by the caller, so narrow panes still fit.
            out.bar.kind = glass::InfoBarKind::Neutral;
            out.labels[0] = pulse::l10n::Get(pane.compare_diff_only ? pulse::l10n::StringId::CompareShowAll
                                                                    : pulse::l10n::StringId::CompareDiffOnly);
            out.labels[1] = pulse::l10n::Get(pulse::l10n::StringId::CompareExit);
            out.regions[0] = HitTestResult::CompareDiffToggle;
            out.regions[1] = HitTestResult::CompareExit;
            out.indices[0] = out.indices[1] = pane_index;
        } else {
            out.bar.title = pane.banner_title;
            out.bar.message = pane.banner_message;
            out.bar.show_close = pane.banner_dismissible;
            for (int i = 0; i < 2; ++i) {
                const PaneBannerAction action = pane.banner_actions[i];
                if (action == PaneBannerAction::None) continue;
                out.labels[i] = pane.banner_action_labels[i].empty() ? PaneBannerActionLabel(action)
                                                                     : pane.banner_action_labels[i];
                out.regions[i] = action == PaneBannerAction::ManageIndex ? HitTestResult::ContentIndexManage
                    : action == PaneBannerAction::AddNetworkIndex ? HitTestResult::NetworkIndexAdd
                    : HitTestResult::PaneBannerButton;
                out.indices[i] = out.regions[i] == HitTestResult::PaneBannerButton ? static_cast<int>(action) : pane_index;
            }
        }
        for (int i = 0; i < 2; ++i) out.bar.actions[i] = out.labels[i];
    }

    // Folder compare status colors (rows, banner chips).
    D2D1_COLOR_F CompareMarkColor(uint8_t mark, bool dark) {
        switch (static_cast<CompareMark>(mark)) {
        case CompareMark::OnlyHere: return HexColor(dark ? 0x3FB950u : 0x1A7F37u);
        case CompareMark::Newer:    return HexColor(dark ? 0x58A6FFu : 0x0969DAu);
        case CompareMark::Older:    return HexColor(dark ? 0xD29922u : 0x9A6700u);
        default:                    return HexColor(dark ? 0xBC8CFFu : 0x8250DFu);
        }
    }

    float TagQueryBarHeight(const PaneViewModel& pane, float scale) {
        if (!pane.is_tag_query) return 0.0f;
        return (kTagQueryRowDip + (pane.tag_query_refine.empty() ? 0.0f : kTagQueryRefineDip)) * scale;
    }

    // 重复文件 tab: the three pass cards under the banner while it compares.
    constexpr float kDupFunnelDip = 66.0f;
    float DupFunnelHeight(const PaneViewModel& pane, float scale) {
        return pane.dup_funnel.on ? kDupFunnelDip * scale : 0.0f;
    }

    // This PC in details view: the 存储总览 card over two or more drives.
    constexpr float kDriveOverviewDip = 102.0f;
    float DriveOverviewHeight(const PaneViewModel& pane, float scale) {
        return pane.this_pc_columns && pane.drive_overview.On() ? kDriveOverviewDip * scale : 0.0f;
    }

    float PaneExtraTop(const PaneViewModel& pane, float scale, float width, Compositor* compositor) {
        return PaneBannerHeight(pane, width, scale, compositor) + TagQueryBarHeight(pane, scale) +
               DupFunnelHeight(pane, scale) + DriveOverviewHeight(pane, scale) +
               (pane.is_recent ? kRecentControlsDip * scale : 0.0f) +
               (pane.is_query_search ? kSearchFiltersDip * scale : 0.0f) +
               (pane.is_changes ? 36.0f * scale : 0.0f);
    }

    void FillSearchFilterChipLabels(const std::wstring& query, std::wstring labels[5]) {
        const app::AdvancedSearchSpec spec = app::ParseSearchQuery(query);
        auto kind_label = [&] {
            switch (spec.kind) {
            case pulse::index::SearchKind::Folder:
                return pulse::l10n::Get(pulse::l10n::StringId::KindFolder);
            case pulse::index::SearchKind::Document:
                return pulse::l10n::Get(pulse::l10n::StringId::KindDocument);
            case pulse::index::SearchKind::Image:
                return pulse::l10n::Get(pulse::l10n::StringId::KindImage);
            case pulse::index::SearchKind::Video:
                return pulse::l10n::Get(pulse::l10n::StringId::KindVideo);
            case pulse::index::SearchKind::Audio:
                return pulse::l10n::Get(pulse::l10n::StringId::KindAudio);
            case pulse::index::SearchKind::Archive:
                return pulse::l10n::Get(pulse::l10n::StringId::KindArchive);
            case pulse::index::SearchKind::Code:
                return pulse::l10n::Get(pulse::l10n::StringId::KindCode);
            case pulse::index::SearchKind::Custom:
                return spec.custom_exts.empty()
                    ? pulse::l10n::Get(pulse::l10n::StringId::KindCustom)
                    : spec.custom_exts;
            default:
                return pulse::l10n::Get(pulse::l10n::StringId::SearchChipType);
            }
        };
        auto date_label = [&] {
            switch (spec.date) {
            case app::DatePreset::Today:
                return pulse::l10n::Get(pulse::l10n::StringId::DateToday);
            case app::DatePreset::Yesterday:
                return pulse::l10n::Get(pulse::l10n::StringId::DateYesterday);
            case app::DatePreset::ThisWeek:
                return pulse::l10n::Get(pulse::l10n::StringId::DateThisWeek);
            case app::DatePreset::ThisMonth:
                return pulse::l10n::Get(pulse::l10n::StringId::DateThisMonth);
            case app::DatePreset::ThisYear:
                return pulse::l10n::Get(pulse::l10n::StringId::DateThisYear);
            default:
                return pulse::l10n::Get(pulse::l10n::StringId::SearchChipDate);
            }
        };
        auto size_label = [&] {
            switch (spec.size) {
            case app::SizePreset::Empty:
                return pulse::l10n::Get(pulse::l10n::StringId::SizeEmpty);
            case app::SizePreset::Lt1MB:
                return pulse::l10n::Get(pulse::l10n::StringId::SizeLt1MB);
            case app::SizePreset::From1To10MB:
                return pulse::l10n::Get(pulse::l10n::StringId::Size1To10MB);
            case app::SizePreset::Gt10MB:
                return pulse::l10n::Get(pulse::l10n::StringId::SizeGt10MB);
            case app::SizePreset::Gt100MB:
                return pulse::l10n::Get(pulse::l10n::StringId::SizeGt100MB);
            case app::SizePreset::Gt1GB:
                return pulse::l10n::Get(pulse::l10n::StringId::SizeGt1GB);
            default:
                return pulse::l10n::Get(pulse::l10n::StringId::SearchChipSize);
            }
        };
        labels[0] = kind_label();
        labels[1] = date_label();
        labels[2] = size_label();
        if (spec.content.empty()) {
            labels[3] = pulse::l10n::Get(pulse::l10n::StringId::SearchChipContent);
        } else {
            // "Contents: word" so the chip says what the word filters.
            std::wstring text(spec.content.size() + 64, L'\0');
            const int n = swprintf_s(text.data(), text.size(),
                pulse::l10n::Get(pulse::l10n::StringId::SearchChipContentFormat).c_str(),
                spec.content.c_str());
            text.resize(n > 0 ? static_cast<size_t>(n) : 0);
            labels[3] = text.empty() ? spec.content : text;
        }
        labels[4] = pulse::l10n::Get(pulse::l10n::StringId::AdvancedSearch);
    }

    // The Advanced chip leads the row so it is never the one clipped by a narrow pane.
    inline constexpr int kSearchFilterOrder[5] = {4, 0, 1, 2, 3};
    inline constexpr const wchar_t* kSearchAdvancedGlyph = L"\xE9E9";

    void SearchFilterChipWidthsPx(const glass::Painter& painter, float scale,
                                  const std::wstring labels[5], float widths[5]) {
        const float cap = 220.0f * scale;
        const float min_w = 32.0f * scale;
        for (int i = 0; i < 5; ++i) {
            float w = painter.MeasureButtonWidth(labels[i], i == 4 ? kSearchAdvancedGlyph : L"", i < 3);
            if (w < 1.0f) {
                float dip = 18.0f + (i < 3 ? 20.0f : 0.0f);
                for (wchar_t c : labels[i]) dip += (c > 0x7F) ? 13.0f : 7.4f;
                w = dip * scale;
            }
            // Hinting can overhang the measured advance by a pixel or two.
            widths[i] = std::min(cap, std::max(min_w, std::ceil(w + 4.0f * scale)));
        }
    }

    D2D1_RECT_F SearchFilterRect(const D2D1_RECT_F& pane, float header_height,
                                 float scale, int index, const float widths_px[5]) {
        float x = pane.left + 10.0f * scale;
        const float gap = 8.0f * scale;
        for (int slot = 0; slot < 5 && kSearchFilterOrder[slot] != index; ++slot)
            x += widths_px[kSearchFilterOrder[slot]] + gap;
        const float top = pane.top + header_height + 5.0f * scale;
        const float width = widths_px[std::clamp(index, 0, 4)];
        return D2D1::RectF(x, top, x + width, top + 30.0f * scale);
    }

    D2D1_RECT_F RecentFilterRect(const D2D1_RECT_F& pane, float header_height,
                                 float scale, int index) {
        const float top = pane.top + header_height + 5.0f * scale;
        const float left = pane.left + 10.0f * scale + index * 72.0f * scale;
        return D2D1::RectF(left, top, left + 72.0f * scale, top + 30.0f * scale);
    }

    D2D1_RECT_F RecentClearRect(const D2D1_RECT_F& pane, float header_height,
                                float scale) {
        const float top = pane.top + header_height + 5.0f * scale;
        return D2D1::RectF(pane.right - 42.0f * scale, top,
                           pane.right - 10.0f * scale, top + 30.0f * scale);
    }

    bool SidebarItemHasUnpin(const SidebarItem& item) {
        return item.tab_row || item.removable || (item.indent == 0 && item.path.starts_with(L"pulse:workspace:"));
    }

    D2D1_RECT_F WorkspaceUnpinRect(const D2D1_RECT_F& row, float scale) {
        const float size = 18.0f * scale;
        const float pad = 8.0f * scale;
        const float right = row.right - pad;
        const float top = row.top + ((row.bottom - row.top) - size) * 0.5f;
        return D2D1::RectF(right - size, top, right, top + size);
    }

    D2D1_RECT_F SidebarExpandRect(const D2D1_RECT_F& row, float scale) {
        const float size = 22.0f * scale;
        const float right = row.right - 6.0f * scale;
        const float top = row.top + ((row.bottom - row.top) - size) * 0.5f;
        return D2D1::RectF(right - size, top, right, top + size);
    }

    // 收藏夹 root: 改成横向收藏栏, just left of the chevron.
    D2D1_RECT_F SidebarBarSwitchRect(const D2D1_RECT_F& row, float scale) {
        const D2D1_RECT_F expand = SidebarExpandRect(row, scale);
        const float right = expand.left - 2.0f * scale;
        return D2D1::RectF(right - (expand.right - expand.left), expand.top, right, expand.bottom);
    }

    bool PathIsSelfOrChild(const std::wstring& root_in, const std::wstring& path_in) {
        // Sidebar items hold normalized paths (\\?\C:\..., \\?\UNC\...), while the
        // pane path is display text without that prefix; compare both as display
        // text or file-system rows never match.
        const std::wstring root = pulse::path::FriendlyPathText(root_in);
        const std::wstring path = pulse::path::FriendlyPathText(path_in);
        if (root.empty() || path.empty()) return false;
        if (_wcsicmp(root.c_str(), path.c_str()) == 0) return true;
        std::wstring prefix = root;
        if (prefix.back() != L'\\' && prefix.back() != L'/') prefix.push_back(L'\\');
        return path.size() >= prefix.size() &&
            _wcsnicmp(path.c_str(), prefix.c_str(), prefix.size()) == 0;
    }

    // ---------------------------------------------------------------------
    // Staging tray card stack. Shared by DrawTrayDeck and HitTest so the two
    // can never disagree about where a card is. The top card sits at the
    // resting rect; up to two cards peek out underneath (shifted down,
    // scaled around their bottom centre, dimmed). Poses (depth, drag/throw
    // offsets, tumble) come pre-animated from the app side.
    // ---------------------------------------------------------------------
    struct TrayStackGeom {
        D2D1_RECT_F card{};     // resting rect of the top card (px)
        float thumb = 0.0f;     // thumbnail edge (px)
        float radius = 0.0f;    // card corner radius (px)
        float scale = 1.0f;
    };

    TrayStackGeom TrayStackGeometry(const D2D1_RECT_F& panel, float scale, float thumb_dip) {
        TrayStackGeom g;
        g.scale = scale;
        g.thumb = TrayThumbDip(thumb_dip) * scale;
        g.radius = 12.0f * scale;
        const float top = panel.top + 38.0f * scale;
        g.card = D2D1::RectF(panel.left + 10.0f * scale, top, panel.right - 10.0f * scale,
                             top + TrayCardHeightDip(thumb_dip) * scale);
        return g;
    }

    // Peeking layer pose for a (fractional) depth: vertical shift in DIPs,
    // scale, dim overlay strength and opacity. depth 2..3 fades out.
    struct TrayLayer { float dy = 0.0f; float scale = 1.0f; float dim = 0.0f; float opacity = 1.0f; };
    TrayLayer TrayLayerAt(float depth, float spread) {
        static constexpr float kDy[4] = {0.0f, 9.0f, 17.0f, 17.0f};
        static constexpr float kDySpread[4] = {0.0f, 4.0f, 8.0f, 8.0f};
        static constexpr float kScale[4] = {1.0f, 0.94f, 0.88f, 0.88f};
        static constexpr float kScaleSpread[4] = {0.0f, 0.01f, 0.02f, 0.02f};
        static constexpr float kDim[4] = {0.0f, 1.0f, 1.8f, 1.8f};
        const float d = std::clamp(depth, 0.0f, 3.0f);
        const int i = std::min(2, static_cast<int>(std::floor(d)));
        const float f = d - static_cast<float>(i);
        const float s = std::clamp(spread, 0.0f, 1.0f);
        auto lerp = [f](float a, float b) { return a + (b - a) * f; };
        TrayLayer l;
        l.dy = lerp(kDy[i] + kDySpread[i] * s, kDy[i + 1] + kDySpread[i + 1] * s);
        l.scale = lerp(kScale[i] + kScaleSpread[i] * s, kScale[i + 1] + kScaleSpread[i + 1] * s);
        l.dim = lerp(kDim[i], kDim[i + 1]);
        l.opacity = d <= 2.0f ? 1.0f : std::clamp(3.0f - d, 0.0f, 1.0f);
        return l;
    }

    struct TrayCardPose {
        D2D1_MATRIX_3X2_F m = D2D1::Matrix3x2F::Identity(); // card-rest space -> panel space
        float dim = 0.0f;       // 0..~1.8 layer dimming (renderer maps per theme)
        float opacity = 1.0f;
    };

    TrayCardPose TrayCardPoseOf(const TrayStackGeom& g, const TrayCardView& card, float spread) {
        const TrayLayer layer = TrayLayerAt(card.depth, spread);
        const float appear = std::clamp(card.appear, 0.0f, 1.0f);
        const float hover = std::clamp(card.hover, 0.0f, 1.0f);
        const float w = g.card.right - g.card.left;
        const float s = layer.scale * card.shrink * (1.0f + 0.05f * (1.0f - appear));
        const D2D1_POINT_2F pivot = D2D1::Point2F((g.card.left + g.card.right) * 0.5f, g.card.bottom);
        const D2D1_POINT_2F centre = D2D1::Point2F((g.card.left + g.card.right) * 0.5f,
                                                   (g.card.top + g.card.bottom) * 0.5f);
        const float tx = card.fly * w + card.dx * g.scale;
        const float ty = (layer.dy + card.dy - 2.0f * hover - 34.0f * (1.0f - appear)) * g.scale;
        TrayCardPose p;
        p.m = D2D1::Matrix3x2F::Scale(s, s, pivot) *
              D2D1::Matrix3x2F::Rotation(card.angle, centre) *
              D2D1::Matrix3x2F::Translation(tx, ty);
        p.dim = layer.dim;
        p.opacity = std::clamp(card.opacity, 0.0f, 1.0f) * layer.opacity * (0.15f + 0.85f * appear);
        return p;
    }

    // Back-to-front paint order: deeper layers first, ghosts under live cards
    // at the same depth, then anything flagged on_top (dragged / flying out).
    std::vector<int> TrayCardPaintOrder(const TrayDeckView& deck) {
        std::vector<int> order(deck.cards.size());
        for (int i = 0; i < static_cast<int>(order.size()); ++i) order[static_cast<size_t>(i)] = i;
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            const TrayCardView& ca = deck.cards[static_cast<size_t>(a)];
            const TrayCardView& cb = deck.cards[static_cast<size_t>(b)];
            if (ca.on_top != cb.on_top) return cb.on_top;
            if (std::abs(ca.depth - cb.depth) > 0.001f) return ca.depth > cb.depth;
            if (ca.ghost != cb.ghost) return ca.ghost;
            return a > b;
        });
        return order;
    }

    // Close badge centre in card-rest space.
    D2D1_POINT_2F TrayCloseCentre(const TrayStackGeom& g) {
        return D2D1::Point2F(g.card.right - 17.0f * g.scale, g.card.top + 17.0f * g.scale);
    }

    // Copy/move intent chip, bottom-right in card-rest space.
    D2D1_RECT_F TrayIntentRect(const TrayStackGeom& g) {
        const float w = 40.0f * g.scale, h = 18.0f * g.scale, m = 8.0f * g.scale;
        return D2D1::RectF(g.card.right - m - w, g.card.bottom - m - h,
                           g.card.right - m, g.card.bottom - m);
    }

    // Hit test a point against a posed card (inverse transform into rest space).
    bool TrayCardHit(const TrayStackGeom& g, const TrayCardView& card, float spread,
                     float x, float y, bool* close_zone, bool* intent_zone = nullptr) {
        TrayCardPose pose = TrayCardPoseOf(g, card, spread);
        D2D1::Matrix3x2F m = *D2D1::Matrix3x2F::ReinterpretBaseType(&pose.m);
        if (!m.Invert()) return false;
        const D2D1_POINT_2F local = m.TransformPoint(D2D1::Point2F(x, y));
        if (local.x < g.card.left || local.x >= g.card.right ||
            local.y < g.card.top || local.y >= g.card.bottom) return false;
        if (close_zone) {
            const D2D1_POINT_2F c = TrayCloseCentre(g);
            const float dx = local.x - c.x, dy = local.y - c.y;
            *close_zone = dx * dx + dy * dy <= (11.0f * g.scale) * (11.0f * g.scale);
        }
        if (intent_zone) {
            const D2D1_RECT_F ir = TrayIntentRect(g);
            const float slop = 3.0f * g.scale;
            *intent_zone = local.x >= ir.left - slop && local.x < ir.right + slop &&
                           local.y >= ir.top - slop && local.y < ir.bottom + slop;
        }
        return true;
    }

    // "2 / 5": position of the top card in the cyclic stack.
    std::wstring TrayIndexText(const TrayDeckView& deck) {
        if (deck.total_count <= 0) return L"";
        wchar_t buf[32];
        swprintf_s(buf, L"%d / %d", (deck.offset % deck.total_count) + 1, deck.total_count);
        return buf;
    }

    // Footer row: pager (‹ n / N ›) on the left when there is more than one
    // card, totals after it, 清空 on the right (TrayClear slot).
    struct TrayFooterGeom {
        D2D1_RECT_F row{};
        D2D1_RECT_F prev{};
        D2D1_RECT_F index{};
        D2D1_RECT_F next{};
        D2D1_RECT_F totals{};
        D2D1_RECT_F compare{};   // "⇄ Compare" pill (two staged files)
        bool pager = false;
    };
    TrayFooterGeom TrayFooterGeometry(const D2D1_RECT_F& panel, float scale, int total,
                                      float index_text_w, bool compare = false) {
        TrayFooterGeom f;
        const float h = 22.0f * scale;
        const float bottom = panel.bottom - 8.0f * scale;
        f.row = D2D1::RectF(panel.left + 10.0f * scale, bottom - h,
                            panel.right - 10.0f * scale, bottom);
        float x = f.row.left - 4.0f * scale;
        f.pager = total > 1;
        if (f.pager) {
            const float b = 22.0f * scale;
            f.prev = D2D1::RectF(x, f.row.top, x + b, f.row.bottom);
            x += b;
            f.index = D2D1::RectF(x, f.row.top, x + index_text_w + 4.0f * scale, f.row.bottom);
            x = f.index.right;
            f.next = D2D1::RectF(x, f.row.top, x + b, f.row.bottom);
            x += b + 4.0f * scale;
        } else {
            x = f.row.left;
        }
        f.totals = D2D1::RectF(x, f.row.top, f.row.right - 76.0f * scale, f.row.bottom);
        if (compare) {
            const float right = f.row.right - 78.0f * scale;
            f.compare = D2D1::RectF(right - 76.0f * scale, f.row.top, right, f.row.bottom);
            f.totals.right = std::max(f.totals.left, f.compare.left - 4.0f * scale);
        }
        return f;
    }

    // ---------------------------------------------------------------------
    // Details panel: one layout for draw + hit-test (tray-deck idiom).
    // ---------------------------------------------------------------------

    // Fixed 16:10 band driven by the panel width; no manual resize.
    // fit_content (the two bands, v7 预览按内容收缩): a folder, or a file with no
    // picture, page or media to show, gets a 168 DIP band, not an empty block.
    float DetailsPreviewHeight(const D2D1_RECT_F& panel, float scale, float expansion,
                               const DetailsPanelView& details, bool fit_content = false) {
        const float w = panel.right - panel.left - 24.0f * scale - 24.0f * scale;
        const float h = w * 0.85f;
        const float available = std::max(1.0f, panel.bottom - panel.top - 40.0f * scale);
        std::wstring extension;
        const auto dot = details.path.find_last_of(L'.');
        const auto slash = details.path.find_last_of(L"/\\");
        if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
            extension = details.path.substr(dot);
            std::transform(extension.begin(), extension.end(), extension.begin(),
                           [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        }
        const bool media = !details.is_dir && details.multi_count <= 1 &&
            (preview::IsVideoExtension(extension) || preview::IsAudioExtension(extension) ||
             ffmpeg::IsVideoExtension(extension) || ffmpeg::IsAudioExtension(extension));
        const bool document = !details.is_dir && (preview::IsTextExtension(extension) ||
            preview::IsPdfRasterExtension(extension) || preview::IsArchiveExtension(extension) ||
            extension == L".docx" || extension == L".epub" || extension == L".xlsx");
        const bool plain = fit_content && details.multi_count <= 1 && !media && !document &&
            (details.is_dir || !preview::IsImageExtension(extension));
        // Text/pages need readable vertical space; media gets only two control rows.
        const float content = plain ? 168.0f * scale : media ? std::clamp(w*9.0f/16.0f, 150.0f*scale, 300.0f*scale)
            : document ? std::clamp(w*1.15f, 280.0f*scale, 400.0f*scale)
            : std::clamp(h, 220.0f*scale, 360.0f*scale);
        float normal = std::min(available, content + (media ? 88.0f : plain ? 0.0f : 26.0f)*scale);
        // Under the band the name and type (and, for one item, the 打开 / 新标签页 /
        // 复制路径 / 更多 row) stay in view: 12 top + 32 fold band + 46 name + 44
        // buttons + 8 (LayoutDetailsPanel). A short panel keeps a 160 DIP preview
        // and scrolls the rest; an expanded preview still takes the whole panel.
        const float below = (details.multi_count <= 1 ? 142.0f : 98.0f) * scale;
        normal = std::max(std::min(normal, panel.bottom - panel.top - below), std::min(normal, 160.0f * scale));
        return normal + (available - normal) * std::clamp(expansion, 0.0f, 1.0f);
    }
    float DetailsPreviewBand(float preview_h, float scale) {
        return preview_h + 32.0f * scale;
    }

    // Display order: 基本信息 / 标签 / 属性 / 安全 / 其他. Collapsed state is
    // keyed by def.id, so reordering is safe.
    struct DetailsSectionDef { int id; pulse::l10n::StringId label; };
    constexpr DetailsSectionDef kDetailsSections[] = {
        { 0, pulse::l10n::StringId::DetailsBasic },
        { 5, pulse::l10n::StringId::Git },   // only inside a repository
        { 2, pulse::l10n::StringId::DetailsTags },
        { 1, pulse::l10n::StringId::DetailsAttributes },
        { 3, pulse::l10n::StringId::DetailsSecurity },
        { 4, pulse::l10n::StringId::DetailsOther },
    };

    // Button row labels, shared between layout (width measurement) and drawing.
    constexpr pulse::l10n::StringId kDetailsButtonLabels[4] = {
        pulse::l10n::StringId::Open, pulse::l10n::StringId::OpenNewTab,
        pulse::l10n::StringId::CopyPath, pulse::l10n::StringId::More,
    };

    // Manual divider minimums and fallback widths (DIP). Automatic layouts
    // measure the displayed metadata instead of reserving a fixed type width.
    constexpr float kDetailsMinNameDip = 80.0f;
    constexpr float kDetailsMinPathDip = 110.0f;
    constexpr float kDetailsMinDateDip = 92.0f;
    constexpr float kDetailsMinTypeDip = 48.0f;
    constexpr float kDetailsMinSizeDip = 48.0f;
    constexpr float kDetailsDateDip = 130.0f;
    constexpr float kDetailsTypeDip = 128.0f;
    constexpr float kDetailsSizeDip = 90.0f;
    constexpr float kDetailsFitNameDip = 210.0f;     // narrower name: drop Type, then Date
    constexpr float kDetailsFitPathDip = 150.0f;     // search: narrower path moves under the name
    constexpr float kDetailsTwoLineMinRowDip = 42.0f;
    constexpr float kSizeUnitDip = 28.0f;            // unit sub-column ("KB", "MB") of Size
    constexpr float kTypeChipPadDip = 5.0f;
    constexpr float kTypeChipGapDip = 6.0f;

    std::wstring WeekdayName(int day) {
        const std::wstring all = pulse::l10n::Get(pulse::l10n::StringId::DateWeekdays);
        size_t start = 0;
        for (int i = 0; i < day; ++i) {
            const size_t comma = all.find(L',', start);
            if (comma == std::wstring::npos) return L"";
            start = comma + 1;
        }
        const size_t end = all.find(L',', start);
        return all.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
    }

    // The user's first day of the week, Sunday = 0 like SYSTEMTIME::wDayOfWeek.
    int FirstDayOfWeek() {
        DWORD value = 0;  // LOCALE_IFIRSTDAYOFWEEK counts from Monday = 0
        if (!GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IFIRSTDAYOFWEEK | LOCALE_RETURN_NUMBER,
                             reinterpret_cast<LPWSTR>(&value), sizeof(value) / sizeof(wchar_t)) ||
            value > 6)
            return 1;
        return static_cast<int>((value + 1) % 7);
    }

    std::wstring LastWeekdayName(int day) {
        wchar_t text[64];
        swprintf_s(text, pulse::l10n::Get(pulse::l10n::StringId::DateLastWeekFormat).c_str(),
                   WeekdayName(day).c_str());
        return text;
    }

    // Recent times read faster relative to today: "今天 14:32", "昨天 09:10",
    // "周三 18:00" this week, "上周五 18:00" earlier in the last 7 days, this
    // year "4月13日 22:28", older "2024-04-02".
    std::wstring SmartListDate(uint64_t filetime) {
        if (!filetime) return L"";
        FILETIME ft{static_cast<DWORD>(filetime), static_cast<DWORD>(filetime >> 32)};
        FILETIME local{};
        SYSTEMTIME st{};
        if (!FileTimeToLocalFileTime(&ft, &local) || !FileTimeToSystemTime(&local, &st)) return L"";
        SYSTEMTIME now{};
        GetLocalTime(&now);
        auto day_number = [](SYSTEMTIME day) {
            day.wHour = day.wMinute = day.wSecond = day.wMilliseconds = 0;
            FILETIME f{};
            SystemTimeToFileTime(&day, &f);
            return static_cast<long long>(((static_cast<uint64_t>(f.dwHighDateTime) << 32) |
                                           f.dwLowDateTime) / 864000000000ull);
        };
        const long long diff = day_number(now) - day_number(st);
        wchar_t hm[16];
        swprintf_s(hm, L"%02u:%02u", st.wHour, st.wMinute);
        using pulse::l10n::StringId;
        switch (ClassifyRecentDay(diff, now.wDayOfWeek, FirstDayOfWeek())) {
        case RecentDayLabel::Today: return pulse::l10n::Get(StringId::DateToday) + L" " + hm;
        case RecentDayLabel::Yesterday: return pulse::l10n::Get(StringId::DateYesterday) + L" " + hm;
        case RecentDayLabel::ThisWeek: return WeekdayName(st.wDayOfWeek) + L" " + hm;
        case RecentDayLabel::LastWeek: return LastWeekdayName(st.wDayOfWeek) + L" " + hm;
        case RecentDayLabel::Date: break;
        }
        wchar_t text[64];
        if (diff > 0 && st.wYear == now.wYear) {
            swprintf_s(text, pulse::l10n::Get(StringId::DateMonthDayFormat).c_str(), st.wMonth, st.wDay);
            return std::wstring(text) + L" " + hm;
        }
        if (diff < 0) {
            swprintf_s(text, L"%04u-%02u-%02u %s", st.wYear, st.wMonth, st.wDay, hm);
            return text;
        }
        swprintf_s(text, L"%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
        return text;
    }

    // Widest strings SmartListDate can produce (column fitting).
    std::vector<std::wstring> SmartDateSamples() {
        using pulse::l10n::StringId;
        std::vector<std::wstring> out{pulse::l10n::Get(StringId::DateToday) + L" 23:59",
                                      pulse::l10n::Get(StringId::DateYesterday) + L" 23:59",
                                      L"2026-12-30"};
        for (int day = 0; day < 7; ++day) {
            out.push_back(WeekdayName(day) + L" 23:59");
            out.push_back(LastWeekdayName(day) + L" 23:59");
        }
        wchar_t text[64];
        swprintf_s(text, pulse::l10n::Get(StringId::DateMonthDayFormat).c_str(), 12u, 30u);
        out.push_back(std::wstring(text) + L" 23:59");
        return out;
    }

    // Uppercase extension shown as a colored chip before the type (<= 6 chars).
    std::wstring TypeChipLabel(const std::wstring& name, bool is_dir) {
        if (is_dir) return L"";
        const size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos || dot == 0 || dot + 1 >= name.size()) return L"";
        std::wstring ext = name.substr(dot + 1);
        if (ext.size() > 6) return L"";
        for (auto& c : ext) {
            if (!std::iswalnum(c)) return L"";
            c = static_cast<wchar_t>(std::towupper(c));
        }
        return ext;
    }

    // Extension chip colors grouped by format family so neighbouring kinds stay
    // distinguishable (CAD vs PDF vs Office ...). Hues are mid-tone; the list
    // painter derives theme-specific ink/fill/edge from them.
    namespace type_chip_detail {
        inline std::wstring Lower(const std::wstring& chip) {
            std::wstring e = chip;
            for (auto& c : e) c = static_cast<wchar_t>(std::towlower(c));
            return e;
        }
        inline bool In(const std::wstring& e, std::initializer_list<const wchar_t*> list) {
            for (const wchar_t* x : list) if (e == x) return true;
            return false;
        }
    }

    // Backup / lock / temp companions (e.g. AutoCAD .bak/.dwl/.dwl2): drawn neutral and quiet.
    bool TypeChipIsAux(const std::wstring& chip) {
        using namespace type_chip_detail;
        const std::wstring e = Lower(chip);
        return In(e, {L"bak", L"dwl", L"dwl2", L"tmp", L"temp", L"old", L"lck", L"lock", L"sv$", L"ac$",
                      L"bk1", L"bk2", L"bk3", L"swp", L"crdownload", L"part"});
    }

    uint32_t TypeChipRgb(const std::wstring& chip) {
        using namespace type_chip_detail;
        const std::wstring e = Lower(chip);
        if (In(e, {L"dwg", L"dxf", L"dwf", L"dwfx", L"dwt", L"dws", L"dgn"})) return 0x0891B2;      // CAD: blueprint cyan
        if (In(e, {L"rvt", L"rfa", L"rte", L"skp", L"3dm", L"ifc", L"nwd", L"nwc", L"max", L"fbx",
                   L"obj", L"stp", L"step", L"igs", L"iges", L"stl"})) return 0x6366F1;                  // BIM / 3D: indigo
        if (e == L"pdf") return 0xDC2626;                                                              // PDF: red
        if (In(e, {L"doc", L"docx", L"docm", L"rtf", L"odt", L"wps"})) return 0x2563EB;               // Word: blue
        if (In(e, {L"xls", L"xlsx", L"xlsm", L"xlsb", L"ods", L"csv", L"et"})) return 0x16A34A;       // Excel: green
        if (In(e, {L"ppt", L"pptx", L"pptm", L"odp", L"dps"})) return 0xEA580C;                       // PowerPoint: orange
        if (In(e, {L"png", L"jpg", L"jpeg", L"gif", L"bmp", L"webp", L"svg", L"ico", L"heic", L"tif",
                   L"tiff", L"psd", L"ai", L"raw"})) return 0xA855F7;                                   // image: purple
        if (In(e, {L"mp4", L"mkv", L"avi", L"mov", L"wmv", L"webm", L"flv", L"m4v"})) return 0xDB2777; // video: pink
        if (In(e, {L"mp3", L"wav", L"flac", L"aac", L"ogg", L"m4a", L"wma"})) return 0x0D9488;         // audio: teal
        if (In(e, {L"zip", L"rar", L"7z", L"tar", L"gz", L"xz", L"cab", L"iso", L"zst"})) return 0xCA8A04; // archive: amber
        if (In(e, {L"exe", L"msi", L"appx", L"msix", L"bat", L"cmd", L"com", L"lnk"})) return 0x65A30D; // program: lime
        if (In(e, {L"dll", L"sys", L"ocx", L"drv", L"cpl", L"mui", L"efi"})) return 0x3B82F6;         // system
        if (In(e, {L"ps1", L"py", L"js", L"ts", L"cpp", L"c", L"h", L"hpp", L"cs", L"java", L"go", L"rs",
                   L"sh", L"json", L"xml", L"yaml", L"yml", L"ini", L"toml", L"cmake", L"html", L"css",
                   L"inf", L"reg"})) return 0xD97706;                                                   // code / config
        if (In(e, {L"txt", L"md", L"log"})) return 0x64748B;                                           // text
        return 0x64748B;
    }

    // "C:\a\b\c\d\e" -> head "C:\…\d\", last "e" (last segment kept whole when possible).
    template <typename Measure>
    std::pair<std::wstring, std::wstring> MiddleEllipsisPath(const std::wstring& path, float width,
                                                             Measure measure) {
        if (path.empty() || measure(path) <= width) return {path, L""};
        const size_t cut = path.find_last_of(L'\\');
        if (cut == std::wstring::npos || cut + 1 >= path.size()) return {path, L""};
        const std::wstring last = path.substr(cut + 1);
        std::vector<std::wstring> parts;
        size_t start = 0;
        while (start < cut) {
            const size_t next = path.find(L'\\', start);
            if (next == std::wstring::npos || next > cut) break;
            parts.push_back(path.substr(start, next - start));
            start = next + 1;
        }
        const std::wstring root = parts.empty() ? L"" : parts.front() + L"\\";
        for (int keep = std::min<int>(2, static_cast<int>(parts.size()) - 1); keep >= 0; --keep) {
            std::wstring head = root + L"\u2026\\";
            for (size_t i = parts.size() - static_cast<size_t>(keep); i < parts.size(); ++i)
                head += parts[i] + L"\\";
            if (measure(head + last) <= width) return {head, last};
        }
        return {L"\u2026\\", last};
    }

    // Longest prefix of text that fits with a trailing ellipsis.
    template <typename Measure>
    std::wstring FitEndEllipsis(const std::wstring& text, float width, Measure measure) {
        if (text.empty() || measure(text) <= width) return text;
        size_t lo = 0, hi = text.size();
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            if (measure(text.substr(0, mid) + L"\u2026") <= width) lo = mid; else hi = mid - 1;
        }
        if (lo > 0 && IS_HIGH_SURROGATE(text[lo - 1])) --lo;
        return text.substr(0, lo) + L"\u2026";
    }

    float MeasureLayoutText(Compositor* compositor, IDWriteFactory2* dwrite,
                            IDWriteTextFormat* format, const std::wstring& text) {
        (void)dwrite;
        return typography::MeasureLine(compositor, format, text);
    }

    // 详情在底部: the metadata column beside the well lays out as the panel
    // does with the well off (no fold bar, no preview-only state). Returns d
    // itself when docked right.
    const DetailsPanelView& DetailsInfoView(const DetailsPanelView& d, bool bottom,
                                            DetailsPanelView& scratch) {
        if (!bottom) return d;
        scratch = d;
        scratch.preview_enabled = false;
        scratch.preview_only = false;
        scratch.strip_layout = true;
        return scratch;
    }

    void LayoutDetailsPanel(const D2D1_RECT_F& panel, float scale,
                            const DetailsPanelView& d, IDWriteFactory2* dwrite,
                            IDWriteTextFormat* small_fmt, Compositor* compositor,
                            float preview_h, DetailsHitRects& out, bool picker_preview = false) {
        const float s = scale;
        const float pad = 12.0f * s;
        // x / w are the current column; the bottom strip moves them per section.
        float x = panel.left + pad;
        float w = panel.right - panel.left - pad * 2.0f;
        out = DetailsHitRects{};
        if (picker_preview && d.picker_save_mode) {
            const auto layout = LayoutPickerSavePreview(panel, scale, d.picker_save_to_tray);
            if (!d.picker_save_to_tray) {
                out.save_after_show = layout.after_show;
                out.save_after_copy = layout.after_copy;
            }
            out.content_height_dip = (panel.bottom - panel.top) / scale;
            return;
        }
        if (!d.has_selection) return;
        if (picker_preview) {
            const auto layout = LayoutPickerPreview(panel, scale, preview_h, d.picker_archive);
            out.preview = layout.preview;
            out.open = layout.enter_archive;
            out.copy_path = layout.copy_path;
            out.new_tab = layout.reveal;
            out.content_height_dip = (panel.bottom - panel.top) / scale;
            return;
        }
        out.preview = D2D1::RectF(x, panel.top + pad, panel.right - pad,
                                  panel.top + pad + preview_h);
        const float previewBottom = panel.top + pad + preview_h;
        // Preview off: no fold bar and no well to hit up there.
        if (d.preview_enabled) {
            out.preview_toggle = D2D1::RectF(x, previewBottom, panel.right - pad,
                std::min(panel.bottom, previewBottom + 28.0f * s));
        }
        if (d.preview_only && d.preview_enabled) {
            out.content_height_dip = (panel.bottom - panel.top) / s;
            return;
        }
        float y = previewBottom + 32.0f * s - d.scroll_y * s;
        // One section's rows from (x, y) in a column w wide; advances y.
        const auto layoutSection = [&](int section_id) {
            switch (section_id) {
            case 0: { // 基本信息
                const int rows = (d.is_dir ? 7 : 6) +
                                 static_cast<int>(d.preview_properties.size());
                y += static_cast<float>(rows) * 18.0f * s + 8.0f * s;
                break;
            }
            case 1: { // 属性: 只读 / 隐藏 checkboxes + 高级… on one row
                const float advW = 64.0f * s, attrRowH = 24.0f * s, g = 8.0f * s;
                const float cbW = (w - advW - g * 2.0f) / 2.0f;
                out.attr_readonly = D2D1::RectF(x, y, x + cbW, y + attrRowH);
                out.attr_hidden = D2D1::RectF(x + cbW + g, y,
                                              x + cbW + g + cbW, y + attrRowH);
                out.attr_advanced = D2D1::RectF(x + w - advW, y, x + w, y + attrRowH);
                y += attrRowH + 8.0f * s;
                break;
            }
            case 2: { // 标签: 添加标签 row + preset chip grid (wraps)
                out.tag_add = D2D1::RectF(x, y, x + w, y + 26.0f * s);
                y += 26.0f * s + 6.0f * s;
                float cx = x;
                const float chipH = 22.0f * s;
                bool any = false;
                for (const auto& chip : d.preset_tags) {
                    const float tw = std::min(72.0f * s,
                        MeasureLayoutText(compositor, dwrite, small_fmt, chip.name));
                    const float cw = tw + 24.0f * s;
                    if (cx + cw > x + w) {
                        cx = x;
                        y += chipH + 6.0f * s; // next row
                    }
                    out.preset_chips.push_back(D2D1::RectF(cx, y, cx + cw,
                                                           y + chipH));
                    out.preset_ids.push_back(chip.tag_index);
                    cx += cw + 8.0f * s;
                    any = true;
                }
                if (any) y += chipH;
                y += 8.0f * s;
                break;
            }
            case 3: // 安全: 所有者(+更改) / 权限
                out.security_change = D2D1::RectF(x + w - 48.0f * s, y, x + w,
                                                  y + 18.0f * s);
                y += 2.0f * 18.0f * s + 8.0f * s;
                break;
            case 4: // 其他: 驱动器/文件系统/可用空间
                y += 3.0f * 18.0f * s + 8.0f * s;
                break;
            case 5: { // Git: branch/status, actions, mini-diff preview, recent history
                y += 2.0f * 18.0f * s + 4.0f * s;
                out.git_open = D2D1::RectF(x, y, x + w, y + 26.0f * s);
                y = out.git_open.bottom + 6.0f * s;
                if (!d.is_dir && d.git_mark != GitMark::None && d.git_summary_ready) {
                    const bool has_discard = d.git_unstaged || d.git_untracked;
                    if (has_discard) {
                        const float btn_gap = 6.0f * s;
                        const float sw = (w - btn_gap) * 0.54f;
                        out.git_stage = D2D1::RectF(x, y, x + sw, y + 26.0f * s);
                        out.git_discard = D2D1::RectF(out.git_stage.right + btn_gap, y, x + w, y + 26.0f * s);
                    } else {
                        out.git_stage = D2D1::RectF(x, y, x + w, y + 26.0f * s);
                        out.git_discard = {};
                    }
                    y += 26.0f * s + 8.0f * s;
                }
                if (!d.git_preview_lines.empty()) {
                    const size_t nlines = (std::min<size_t>)(6, d.git_preview_lines.size());
                    y += 10.0f * s + static_cast<float>(nlines) * 16.0f * s + 8.0f * s;
                }
                if (!d.git_history.empty()) {
                    out.git_history = D2D1::RectF(x + w - 76.0f * s, y, x + w, y + 20.0f * s);
                    y += 22.0f * s;
                    const size_t hn = (std::min<size_t>)(3, d.git_history.size());
                    for (size_t i = 0; i < hn; ++i) {
                        out.git_hist_restore[i] = D2D1::RectF(x + w - 76.0f * s, y + 16.0f * s, x + w, y + 34.0f * s);
                        y += 38.0f * s;
                    }
                }
                y += 2.0f * s;
                break;
            }
            default: break;
            }
        };
        if (d.strip_layout) {
            // 详情在底部: a fixed header band (name on the left, 打开 / 新标签页 /
            // 复制路径 / 更多 then 预览 / 星标 / 重命名 on the right) over the
            // sections as columns, each placed in the shortest column so far.
            const float stripX = x, stripW = w;
            const float top = panel.top + pad;
            const float headH = 40.0f * s;
            if (d.multi_count <= 1) {
                const float icon = 22.0f * s, iy = top + (headH - icon) * 0.5f;
                out.rename = D2D1::RectF(x + w - icon, iy, x + w, iy + icon);
                out.star = D2D1::RectF(out.rename.left - 4.0f * s - icon, iy, out.rename.left - 4.0f * s, iy + icon);
                out.preview_enable = D2D1::RectF(out.star.left - 4.0f * s - icon, iy,
                                                 out.star.left - 4.0f * s, iy + icon);
                const float btnH = 30.0f * s, by = top + (headH - btnH) * 0.5f, gap = 6.0f * s;
                float bw[4] = { 0.0f, 0.0f, 0.0f, btnH };   // 更多 is a square icon button
                for (int i = 0; i < 3; ++i) {
                    const float label = dwrite && small_fmt
                        ? MeasureLayoutText(compositor, dwrite, small_fmt, pulse::l10n::Get(kDetailsButtonLabels[i]))
                        : 56.0f * s;
                    bw[i] = label + 40.0f * s;   // 12 + 16 icon + 6 ... label ... 12
                }
                const float right = out.preview_enable.left - 12.0f * s;
                const float minName = 160.0f * s;
                const auto total = [&] { return bw[0] + bw[1] + bw[2] + bw[3] + 3.0f * gap; };
                // Too narrow for the name: 新标签页 and 复制路径 go icon-only, then 打开.
                if (right - x - total() < minName) bw[1] = bw[2] = btnH;
                if (right - x - total() < minName) bw[0] = btnH;
                D2D1_RECT_F* cells[4] = { &out.open, &out.new_tab, &out.copy_path, &out.more };
                float bx = right - total();
                for (int i = 0; i < 4; ++i) {
                    *cells[i] = D2D1::RectF(bx, by, bx + bw[i], by + btnH);
                    bx += bw[i] + gap;
                }
            }
            out.strip_divider_y = top + headH + 10.0f * s;
            const float bodyTop = out.strip_divider_y + 12.0f * s - d.scroll_y * s;
            int sections = 0;
            for (const auto& def : kDetailsSections)
                if (def.id != 5 || !d.git_branch_text.empty()) ++sections;
            for (const auto& sec : d.extension_sections)
                if (!sec.rows.empty()) ++sections;
            constexpr int kMaxColumns = 4;
            const float colGap = 28.0f * s, colMin = 220.0f * s;
            const int cols = d.multi_count > 1 ? 1 : std::clamp(
                static_cast<int>((stripW + colGap) / (colMin + colGap)), 1, std::min(sections, kMaxColumns));
            const float colW = (stripW - colGap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
            float colBottom[kMaxColumns] = { bodyTop, bodyTop, bodyTop, bodyTop };
            if (d.multi_count <= 1) {
                for (const auto& def : kDetailsSections) {
                    if (def.id == 5 && d.git_branch_text.empty()) continue;
                    int col = 0;
                    for (int k = 1; k < cols; ++k)
                        if (colBottom[k] < colBottom[col] - 0.5f) col = k;
                    x = stripX + static_cast<float>(col) * (colW + colGap);
                    w = colW;
                    const float sectionTop = colBottom[col];
                    y = sectionTop + 24.0f * s;   // caption
                    layoutSection(def.id);
                    out.strip_sections.push_back(D2D1::RectF(x, sectionTop, x + w, y));
                    out.strip_section_ids.push_back(def.id);
                    colBottom[col] = y + 10.0f * s;
                }
                for (const auto& sec : d.extension_sections) {
                    if (sec.rows.empty()) continue;
                    int col = 0;
                    for (int k = 1; k < cols; ++k)
                        if (colBottom[k] < colBottom[col] - 0.5f) col = k;
                    x = stripX + static_cast<float>(col) * (colW + colGap);
                    w = colW;
                    const float sectionTop = colBottom[col];
                    y = sectionTop + 24.0f * s + static_cast<float>(sec.rows.size()) * 18.0f * s + 8.0f * s;
                    out.strip_sections.push_back(D2D1::RectF(x, sectionTop, x + w, y));
                    out.strip_section_ids.push_back(sec.section_id);
                    colBottom[col] = y + 10.0f * s;
                }
                x = stripX;
                w = stripW;
            } else {
                colBottom[0] += 24.0f * s + 2.0f * 18.0f * s + 8.0f * s;   // 信息: 位置 / 已知大小
            }
            float bottomMost = bodyTop;
            for (int k = 0; k < cols; ++k) bottomMost = std::max(bottomMost, colBottom[k]);
            out.content_height_dip = (bottomMost + d.scroll_y * s - panel.top) / s;
            return;
        }
        if (d.multi_count <= 1) {
            // Name row: star then rename pencil on the right edge.
            out.rename = D2D1::RectF(panel.right - pad - 22.0f * s, y,
                                     panel.right - pad, y + 22.0f * s);
            out.star = D2D1::RectF(out.rename.left - 4.0f * s - 22.0f * s, y,
                                   out.rename.left - 4.0f * s, y + 22.0f * s);
            // Preview on/off sits left of the star, so it stays reachable after
            // the well itself collapses.
            out.preview_enable = D2D1::RectF(out.star.left - 4.0f * s - 22.0f * s, y,
                                             out.star.left - 4.0f * s, y + 22.0f * s);
        }
        y += 22.0f * s + 16.0f * s + 8.0f * s; // name + type + gap
        if (d.multi_count <= 1) {
            // Button row: 打开 / 在新标签打开 / 复制路径 / 更多 (icon over label).
            // Buttons size to their measured label width; leftover space is
            // shared equally so the row still spans the panel. Very narrow
            // panels shrink proportionally (labels then ellipsize on draw).
            const float rowH = 40.0f * s;
            const float gap = 6.0f * s;
            const float avail = w - gap * 3.0f;
            const float equal = avail / 4.0f;
            float bw[4] = { equal, equal, equal, equal };
            if (dwrite && small_fmt) {
                float needed_total = 0.0f;
                for (int i = 0; i < 4; ++i) {
                    bw[i] = MeasureLayoutText(compositor, dwrite, small_fmt,
                                              pulse::l10n::Get(kDetailsButtonLabels[i]))
                        + 12.0f * s; // 4s text padding + slack around the label
                    needed_total += bw[i];
                }
                if (needed_total < avail) {
                    const float extra = (avail - needed_total) / 4.0f;
                    for (auto& v : bw) v += extra;
                } else if (needed_total > 0.0f) {
                    const float shrink = avail / needed_total;
                    for (auto& v : bw) v = std::max(40.0f * s, v * shrink);
                }
            }
            D2D1_RECT_F* cells[4] = { &out.open, &out.new_tab, &out.copy_path, &out.more };
            float bx = x;
            for (int i = 0; i < 4; ++i) {
                *cells[i] = D2D1::RectF(bx, y, bx + bw[i], y + rowH);
                bx += bw[i] + gap;
            }
            y += rowH + 4.0f * s;

            for (const auto& def : kDetailsSections) {
                if (def.id == 5 && d.git_branch_text.empty()) continue;
                y += 8.0f * s; // separator gap (line drawn inside DrawDetailsPanel)
                out.section_headers.push_back(D2D1::RectF(x, y, x + w, y + 28.0f * s));
                out.section_ids.push_back(def.id);
                y += 28.0f * s;
                if ((d.collapsed_mask >> def.id) & 1u) { y += 6.0f * s; continue; }
                layoutSection(def.id);
            }
            for (const auto& sec : d.extension_sections) {
                if (sec.rows.empty()) continue;
                y += 8.0f * s; // separator gap (line drawn inside DrawDetailsPanel)
                out.section_headers.push_back(D2D1::RectF(x, y, x + w, y + 28.0f * s));
                out.section_ids.push_back(sec.section_id);
                y += 28.0f * s;
                if (sec.collapsed) { y += 6.0f * s; continue; }
                y += static_cast<float>(sec.rows.size()) * 18.0f * s + 8.0f * s;
            }
        } else {
            // Multi-selection: preview + summary only.
            y += 20.0f * s + 2.0f * 18.0f * s + 8.0f * s;
        }
        out.content_height_dip = (y + d.scroll_y * s - panel.top) / s;
    }

D2D1_RECT_F StepLeftHeaderButton(const D2D1_RECT_F& rc, float scale) {
    const float step = kCommandIconStepDip * scale;
    const float btn = kCommandIconButtonDip * scale;
    return D2D1::RectF(rc.left - step, rc.top, rc.left - (step - btn), rc.bottom);
}
void FillRect(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float x, float y, float w, float h) {
    dc->FillRectangle(D2D1::RectF(x, y, x + w, y + h), br);
}

void FillRoundedRect(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br,
    float x, float y, float w, float h, float r) {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r);
    dc->FillRoundedRectangle(&rr, br);
}
float MeasureTextWidth(IDWriteFactory2* factory, IDWriteTextFormat* fmt, const std::wstring& text) {
    if (!factory || !fmt || text.empty()) return 0.0f;
    const std::uint64_t generation = typography::Generation();
    if (const auto cached = g_text_width_cache.find(TextWidthLookup{fmt, text, generation});
        cached != g_text_width_cache.end()) {
        g_text_width_lru.splice(g_text_width_lru.end(), g_text_width_lru, cached->second.position);
        return cached->second.width;
    }
    const float fallback = fmt->GetFontSize() * static_cast<float>(text.size());
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt,
        10000.0f, 100.0f, &layout)) || !layout.get()) return fallback;
    typography::ApplyTabularDigits(factory, layout.get(), text);
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TEXT_METRICS m{};
    if (FAILED(layout->GetMetrics(&m))) return fallback;
    DWRITE_OVERHANG_METRICS om{};
    layout->GetOverhangMetrics(&om);
    const float width = m.widthIncludingTrailingWhitespace + std::max(0.0f, om.right) + 1.0f;
    constexpr size_t budget = 2 * 1024 * 1024;
    const size_t bytes = text.size() * sizeof(wchar_t);
    if (bytes <= budget) {
        while (!g_text_width_cache.empty() &&
               (g_text_width_cache.size() >= kTextWidthCacheLimit || g_text_width_bytes + bytes > budget)) {
            auto oldest = g_text_width_cache.find(*g_text_width_lru.front());
            g_text_width_lru.pop_front();
            g_text_width_bytes -= oldest->first.text.size() * sizeof(wchar_t);
            g_text_width_cache.erase(oldest);
        }
        auto inserted = g_text_width_cache.emplace(TextWidthKey{fmt, text, generation}, TextWidthValue{width, {}}).first;
        g_text_width_lru.push_back(&inserted->first);
        inserted->second.position = std::prev(g_text_width_lru.end());
        g_text_width_bytes += bytes;
    }
    return width;
}

// Status-bar columns shared by DrawStatusBar and HitTest. Independent of the
// global 4 DIP chrome margin so stats sit clear of the resize grip.
constexpr float kStatusBarPadDip = 12.0f;

struct StatusBarMetrics {
    D2D1_RECT_F bar{};
    D2D1_RECT_F task{};
    D2D1_RECT_F cancel_search{};
    D2D1_RECT_F hint_action{};   // empty unless the hint carries a clickable action
    D2D1_RECT_F undo_chip{}, undo_button{}, redo_button{}, pane_who_label{}, pane_who_sep{}, status_label{}, selection_label{};
    D2D1_RECT_F ai_chip{};       // the AI chip at the far left; empty when hidden
    D2D1_RECT_F git_chip{};      // the Git chip after the status text; empty outside a repo
    std::vector<D2D1_RECT_F> extension_chips; // per status.extension_items; empty rect = dropped
    bool ai_chip_text = false;   // the chip has room for its words (else "✦ AI" only)
    float content_left = 0.0f;   // where everything else starts (right of the AI chip)
    float content_right = 0.0f;  // where everything else ends
    float pad = 0.0f;
    float right_reserved = 0.0f;
};

constexpr float kUndoHistoryRowHeight = 44.0f;
// drag_undo_mockup .hsec: undone rows (listed first) sit under their own
// 24 DIP heading while the list is scrolled to the top.
bool UndoHistoryUndoneSection(const WindowViewModel& vm) {
    return vm.status.history_offset == 0 && !vm.status.history.empty() && vm.status.history.front().undone;
}
D2D1_RECT_F UndoHistoryBounds(const WindowViewModel& vm, const D2D1_RECT_F& full, float scale,
                             float status_height = 0.0f) {
    const bool section = !vm.status.history.empty() && vm.status.history.front().undone;
    const float height = (114.0f + (section ? 24.0f : 0.0f) +
                          46.0f * static_cast<float>(std::min<size_t>(vm.status.history.size(), 7))) * scale;
    const float bottom = full.bottom - std::max(28.0f * scale, status_height) - 8.0f * scale;
    return D2D1::RectF(full.left + 12 * scale, std::max(full.top + 60 * scale, bottom - height),
        // drag_undo_mockup .hist: 440 DIP wide.
        std::min(full.right - 12 * scale, full.left + 452 * scale), bottom);
}

float UndoHistoryRowTop(const WindowViewModel& vm, const D2D1_RECT_F& card, size_t index, float scale) {
    return card.top + (48.0f + 46.0f * static_cast<float>(index - vm.status.history_offset) +
        (UndoHistoryUndoneSection(vm) ? 24.0f : 0.0f) + (vm.status.history[index].undone ? 0.0f : 24.0f)) * scale;
}

constexpr float kAiChipMaxTextDip = 240.0f;

StatusBarMetrics MakeStatusBarMetrics(const WindowViewModel& vm, const D2D1_RECT_F& full,
                                      float scale, float status_height,
                                      IDWriteFactory2* factory, IDWriteTextFormat* small_format) {
    const bool centered_progress = vm.status.query_active || vm.status.task_is_update;
    StatusBarMetrics m;
    m.bar = D2D1::RectF(full.left, full.bottom - status_height, full.right, full.bottom);
    m.pad = kStatusBarPadDip * scale;
    // The AI chip (Pulse 助手) takes the far left; the status text starts
    // right of it.
    D2D1_RECT_F rect = full;
    rect.right = std::max(rect.left, rect.right - PaneLayoutStripWidth(vm, full.right-full.left, scale, factory, small_format) -
        (vm.layout_controls.visible ? 12*scale : 0));
    m.content_left = m.pad;
    const uint32_t hidden = vm.status.hidden_items;
    if (vm.status.ai_state != StatusAiState::Hidden && !(hidden & kStatusHideAi)) {
        // Widths measured in the small face, scaled to the chip's 12.5 DIP.
        float k = 1.0f;
        if (small_format && small_format->GetFontSize() > 0.0f) k = 12.5f * scale / small_format->GetFontSize();
        const std::wstring label = vm.status.ai_label.empty() ? std::wstring(L"AI") : vm.status.ai_label;
        const float label_w = factory && small_format ? MeasureTextWidth(factory, small_format, label) * k * 1.06f + 1.0f
                                                       : 14.0f * scale;
        m.ai_chip_text = vm.status.ai_state != StatusAiState::Idle && !vm.status.ai_text.empty() &&
                         full.right - full.left >= 640.0f * scale && factory && small_format;
        const bool bold_text = vm.status.ai_state == StatusAiState::Waiting || vm.status.ai_state == StatusAiState::Done ||
                               vm.status.ai_state == StatusAiState::Error || vm.status.ai_state == StatusAiState::Warn;
        const float text_w = m.ai_chip_text
            ? (std::min)(kAiChipMaxTextDip * scale,
                         MeasureTextWidth(factory, small_format, vm.status.ai_text) * k * (bold_text ? 1.06f : 1.0f) + 1.0f)
            : 0.0f;
        const float width = AiStatusChipWidth(label_w, text_w, m.ai_chip_text,
                                              vm.status.ai_state == StatusAiState::Busy && vm.status.ai_progress >= 0.0f,
                                              scale);
        const float h = 24.0f * scale;
        const float top = std::round(m.bar.top + (status_height - h) * 0.5f);
        const float left = full.left + m.pad - 4.0f * scale;
        m.ai_chip = D2D1::RectF(left, top, left + width, top + h);
        m.content_left = m.ai_chip.right + 12.0f * scale;
    }
    m.content_right = rect.right;
    m.right_reserved = m.pad;
    const std::wstring* trailing = nullptr;
    if (!centered_progress && !vm.status.performance_text.empty()) {
        trailing = rect.right < 1100.0f * scale
            ? &vm.status.performance_compact_text : &vm.status.performance_text;
    } else if (!centered_progress && !vm.status.hint_text.empty()) {
        trailing = &vm.status.hint_text;
    }
    if (trailing && factory && small_format) {
        const float perfWidth = std::min(rect.right * 0.50f,
            MeasureTextWidth(factory, small_format, *trailing) + 16.0f * scale);
        m.right_reserved = perfWidth + m.pad;
    }
    if (trailing == &vm.status.hint_text && !vm.status.hint_action_text.empty() &&
        !vm.status.query_cancellable && factory && small_format) {
        // The action chip sits at the far right; the hint text moves left of it.
        const float width = MeasureTextWidth(factory, small_format, vm.status.hint_action_text) + 16.0f * scale;
        m.hint_action = D2D1::RectF(std::max(rect.left, rect.right - m.pad - width), m.bar.top + 5.0f * scale,
                                    rect.right - m.pad, m.bar.bottom - 5.0f * scale);
        m.right_reserved += width + 8.0f * scale;
    }
    if (vm.status.query_cancellable) {
        const float width = 22.0f * scale;
        m.cancel_search = D2D1::RectF(std::max(rect.left, rect.right - m.pad - width),
            m.bar.top + 2.0f * scale, rect.right - m.pad, m.bar.bottom - 2.0f * scale);
        m.right_reserved += width + 8.0f * scale;
    }
    const bool has_task = vm.status.query_active || !vm.status.task_text.empty() || vm.status.task_progress >= 0.0f;
    if (has_task) {
        m.task = D2D1::RectF(rect.right * (vm.status.query_cancellable ? 0.40f : 0.48f), m.bar.top,
                             rect.right - m.right_reserved, m.bar.bottom);
    }
    if (centered_progress) {
        // Progress owns the span between the AI chip and the layout controls.
        // Keep cancellation ahead of optional text/track space on very narrow bars.
        const float progress_right = std::max(rect.left, rect.right - m.pad);
        const float progress_left = std::min(progress_right, std::max(rect.left + m.pad, m.content_left));
        const float progress_available = progress_right - progress_left;
        const float cancel_target = vm.status.query_cancellable ? std::min(22.0f * scale, progress_available) : 0.0f;
        const float cancel_gap = vm.status.query_cancellable
            ? std::min(8.0f * scale, progress_available - cancel_target) : 0.0f;
        const float cancel_width = cancel_target + cancel_gap;
        const float width = std::min(progress_available,
            MeasureTextWidth(factory, small_format, vm.status.query_active ? vm.status.query_text : vm.status.task_text) + 112.0f * scale + cancel_width);
        const float left = progress_left + (progress_available - width) * 0.5f;
        m.task = D2D1::RectF(left, m.bar.top, std::max(left, left + width - cancel_width), m.bar.bottom);
        if (vm.status.query_cancellable)
            m.cancel_search = D2D1::RectF(m.task.right + cancel_gap, m.bar.top + 2.0f * scale,
                left + width, m.bar.bottom - 2.0f * scale);
    }
    // Keep the selected size visible before giving width to optional labels.
    const float gap = 14 * scale;
    const float left_limit = centered_progress ? m.task.left - gap :
        rect.right - m.pad - (has_task ? std::min(190.0f * scale, (rect.right - m.content_left) * 0.32f) : 0.0f);
    const float history_reserve = centered_progress || (hidden & kStatusHideUndo) ? 0.0f : 120 * scale;
    const float selection_width =
        (hidden & kStatusHideSelection) ? 0.0f : MeasureTextWidth(factory, small_format, vm.status.selection_text);
    const float before_selection = left_limit - history_reserve -
        (selection_width > 0.0f ? selection_width + gap : 0.0f);
    float cursor = m.content_left;
    if (!(hidden & kStatusHideCount) && !vm.status.active_pane_label.empty() && !vm.status.status_text.empty() &&
        factory && small_format) {
        const std::wstring sep = L" \u00B7 ";
        const float who_w = MeasureTextWidth(factory, small_format, vm.status.active_pane_label);
        const float sep_w = MeasureTextWidth(factory, small_format, sep);
        if (cursor + who_w + sep_w + 48.0f * scale <= before_selection) {
            m.pane_who_label = D2D1::RectF(cursor, m.bar.top, cursor + who_w + 2.0f * scale, m.bar.bottom);
            m.pane_who_sep = D2D1::RectF(cursor + who_w, m.bar.top, cursor + who_w + sep_w + 2.0f * scale, m.bar.bottom);
            cursor += who_w + sep_w;
        }
    }
    const auto column = [&](D2D1_RECT_F& out, float measured, float limit) {
        const float width = std::min(std::max(0.0f, limit - cursor), measured);
        if (width <= 0.0f) return;
        out = D2D1::RectF(cursor, m.bar.top, cursor + width, m.bar.bottom);
        cursor += width + gap;
    };
    if (!(hidden & kStatusHideCount))
        column(m.status_label, MeasureTextWidth(factory, small_format, path::FriendlyPathText(vm.status.status_text)),
               before_selection);
    if (!vm.status.git_text.empty() && !(hidden & kStatusHideGit)) {
        // A padded, clickable chip (git_ui.cpp: the branch / Source Control menu).
        const float chip_pad = 8 * scale;
        const float room = std::max(0.0f, before_selection - cursor);
        const float width = std::min(room, MeasureTextWidth(factory, small_format, vm.status.git_text) + 2 * chip_pad);
        if (width >= 48 * scale) {
            const float mid = (m.bar.top + m.bar.bottom) * 0.5f;
            m.git_chip = D2D1::RectF(cursor - chip_pad * 0.5f, mid - 10 * scale, cursor - chip_pad * 0.5f + width, mid + 10 * scale);
            cursor += width + gap - chip_pad * 0.5f;
        }
    }
    // Plugin items (pulse.statusbar): icon and text chips in registration order; one that no
    // longer fits is dropped whole, and so are the ones after it.
    m.extension_chips.assign(vm.status.extension_items.size(), D2D1_RECT_F{});
    for (size_t i = 0; i < vm.status.extension_items.size(); ++i) {
        const auto& item = vm.status.extension_items[i];
        const float chip_pad = 7 * scale;
        const float icon_w = item.icon ? 14 * scale + (item.text.empty() ? 0.0f : 5 * scale) : 0.0f;
        const float text_w = item.text.empty() ? 0.0f : MeasureTextWidth(factory, small_format, item.text);
        const float width = icon_w + text_w + 2 * chip_pad;
        if (cursor - chip_pad * 0.5f + width > before_selection) break;
        const float mid = (m.bar.top + m.bar.bottom) * 0.5f;
        m.extension_chips[i] = D2D1::RectF(cursor - chip_pad * 0.5f, mid - 10 * scale, cursor - chip_pad * 0.5f + width, mid + 10 * scale);
        cursor += width + gap - chip_pad * 0.5f;
    }
    column(m.selection_label, selection_width,
           std::min(left_limit, std::max(left_limit - history_reserve, cursor + selection_width)));
    const float controls = (vm.status.can_redo ? 98.0f : 70.0f) * scale;
    const float preferred = std::min(240.0f * scale,
        MeasureTextWidth(factory, small_format, vm.status.undo_label) + controls);
    const float available = std::max(0.0f, left_limit - cursor);
    if (!(hidden & kStatusHideUndo) && available >= controls + 24 * scale) {
        m.undo_chip = D2D1::RectF(cursor, (m.bar.top + m.bar.bottom) * 0.5f - 11 * scale, cursor + std::min(preferred, available), (m.bar.top + m.bar.bottom) * 0.5f + 11 * scale);
        m.undo_button = m.undo_chip; m.undo_button.right = cursor + 28 * scale;
        if (vm.status.can_redo) { m.redo_button = m.undo_chip; m.redo_button.left = m.redo_button.right - 28 * scale; }
        cursor = m.undo_chip.right + gap;
    }
    if (!centered_progress) {
        // Right-side hints yield before the count or history capsule.
        m.right_reserved = std::min(m.right_reserved, std::max(m.pad, rect.right - cursor));
        if (m.hint_action.left < cursor) m.hint_action = {};
        if (has_task) {
            // file_ops_mockup: the pill follows the counts and history directly.
            m.task.left = cursor;
            m.task.right = std::max(m.task.left, rect.right - m.right_reserved);
        }
    }
    return m;
}

glass::BadgeKind IndexVolumeBadgeKind(const std::wstring& state) {
    // `state` is the Simplified text reported by the index service (the view
    // model keeps it next to the localized label); Traditional is accepted too.
    const auto has = [&state](const wchar_t* simplified) {
        return state.find(simplified) != std::wstring::npos ||
               state.find(pulse::l10n::Cn(simplified)) != std::wstring::npos;
    };
    if (has(L"失败")) return glass::BadgeKind::Danger;
    if (has(L"非 NTFS") || has(L"不支持")) return glass::BadgeKind::Warning;
    if (has(L"正在") || has(L"等待")) return glass::BadgeKind::Accent;
    if (has(L"就绪") || has(L"实时")) return glass::BadgeKind::Success;
    return glass::BadgeKind::Neutral;
}

// Containing folder of a full item path, for the search-results path column.
std::wstring FolderOf(const std::wstring& path) {
    if (path.empty()) return {};
    std::wstring p = path;
    if (p.starts_with(L"\\\\?\\UNC\\")) p = L"\\\\" + p.substr(8);
    else if (p.starts_with(L"\\\\?\\")) p = p.substr(4);
    while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    const size_t slash = p.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    if (slash == 0) return p.substr(0, 1);
    // "C:\" roots keep the backslash; UNC "\\server\share" keeps both slashes.
    if (slash == 2 && p[1] == L':') return p.substr(0, slash + 1);
    if (slash == 1 && p[0] == L'\\') return p.substr(0, 2);
    return p.substr(0, slash);
}

// 保留原格式和矩形创建布局，避免文本通道拒绝后直接切换栅格化方式。
bool DrawAutoTextLayout(Compositor* compositor, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* br,
                        std::wstring_view text, const D2D1_RECT_F& rc, D2D1_DRAW_TEXT_OPTIONS options) {
    if (!compositor || !compositor->DwriteFactory() || !br) return false;
    const bool native = !typography::UseLumaTextForUi();
    if (native && !typography::HasDecimalDigits(text)) return false;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(compositor->DwriteFactory()->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), fmt,
            rc.right - rc.left, rc.bottom - rc.top, &layout)) || !layout.get()) return false;
    typography::ApplyTabularDigits(compositor->DwriteFactory(), layout.get(), text);
    if (native) compositor->Dc()->DrawTextLayout(D2D1::Point2F(rc.left, rc.top), layout.get(), br, options);
    else compositor->DrawTextLayout(D2D1::Point2F(rc.left, rc.top), layout.get(), br, options);
    return true;
}

// Single-line text with end ellipsis (character granularity) when too wide.
void DrawTextEndEllipsis(ID2D1DeviceContext* dc, IDWriteFactory2* factory,
    IDWriteTextFormat* fmt, ID2D1SolidColorBrush* br, const std::wstring& text,
    float x, float y, float w, float h, Compositor* compositor = nullptr) {
    if (!dc || !fmt || text.empty() || w <= 1.0f || h <= 0.0f) return;
    const D2D1_RECT_F rc = D2D1::RectF(x, y, x + w, y + h);
    if (!factory || MeasureTextWidth(factory, fmt, text) <= w) {
        // 未超宽时保留原格式，使用布局通道而不改变省略规则。
        if (DrawAutoTextLayout(compositor, fmt, br, text, rc, D2D1_DRAW_TEXT_OPTIONS_CLIP)) return;
        dc->DrawText(text.c_str(), (UINT32)text.size(), fmt, &rc, br,
                     D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
        return;
    }
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt,
                                         w, h, &layout)) || !layout.get()) {
        dc->DrawText(text.c_str(), (UINT32)text.size(), fmt, &rc, br,
                     D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
        return;
    }
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    typography::ApplyTabularDigits(factory, layout.get(), text);
    layout->SetTextAlignment(fmt->GetTextAlignment());
    DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
    ComPtr<IDWriteInlineObject> ellipsis;
    factory->CreateEllipsisTrimmingSign(layout.get(), &ellipsis);
    layout->SetTrimming(&trimming, ellipsis.get());
    // 已有的省略布局直接交给布局通道，省略位置由原布局决定。
    if (compositor && typography::UseLumaTextForUi()) {
        compositor->DrawTextLayout(D2D1::Point2F(x, y), layout.get(), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        return;
    }
    dc->DrawTextLayout(D2D1::Point2F(x, y), layout.get(), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// Main-window variant: LumaText draws the line (with its own end ellipsis)
// so labels match the file list; otherwise DirectWrite trims a layout whose
// glyphs LumaText still rasterizes. Paragraph-centred formats only reach
// LumaText's line path, which always centres vertically.
void DrawTextEndEllipsis(Compositor* compositor, IDWriteTextFormat* fmt,
    ID2D1SolidColorBrush* br, const std::wstring& text, float x, float y, float w, float h) {
    if (!compositor || !compositor->Dc() || !fmt || !br || text.empty() || w <= 1.0f || h <= 0.0f) return;
    IDWriteFactory2* factory = compositor->DwriteFactory();
    if (fmt->GetParagraphAlignment() == DWRITE_PARAGRAPH_ALIGNMENT_CENTER && compositor->DrawLumaText(text, fmt, D2D1::RectF(x, y, x + w, y + h), br->GetColor(),
                                 D2D1::ColorF(0, 0.0f), fmt->GetTextAlignment())) {
        return;
    }
    auto* layout=CachedEllipsisLayout(factory,fmt,text,w,h);
    if (!layout) {
        DrawTextEndEllipsis(compositor->Dc(), factory, fmt, br, text, x, y, w, h, compositor);
        return;
    }
    compositor->DrawTextLayout(D2D1::Point2F(x, y), layout, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void DrawTabTitle(ID2D1DeviceContext* dc, IDWriteFactory2* factory,
                         IDWriteTextFormat* fmt, ID2D1SolidColorBrush* br,
                         const std::wstring& text, float x, float y, float w, float h,
                         float scale, Compositor* compositor) {
    if (!dc || !fmt || text.empty() || w <= 1.0f || h <= 1.0f) return;
    const D2D1_RECT_F rc = D2D1::RectF(x, y, x + w, y + h);
    const float fullW = MeasureTextWidth(factory, fmt, text);
    if (fullW <= w) {
        // 标题放得下时沿用原文字和矩形，避免回到原生文字绘制。
        if (DrawAutoTextLayout(compositor, fmt, br, text, rc, D2D1_DRAW_TEXT_OPTIONS_CLIP)) return;
        dc->DrawText(text.c_str(), (UINT32)text.size(), fmt, &rc, br,
                     D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
        return;
    }

    auto draw_ellipsis = [&](const std::wstring& s, float left, float width) {
        if (!factory || width <= 1.0f) return;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(factory->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt,
                                             width, h, &layout)) || !layout.get()) {
            const D2D1_RECT_F clip = D2D1::RectF(left, y, left + width, y + h);
            dc->DrawText(s.c_str(), (UINT32)s.size(), fmt, &clip, br,
                         D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
            return;
        }
        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        ComPtr<IDWriteInlineObject> ellipsis;
        factory->CreateEllipsisTrimmingSign(layout.get(), &ellipsis);
        layout->SetTrimming(&trimming, ellipsis.get());
        // 保留原有词干省略布局，只改变其绘制通道。
        if (compositor && typography::UseLumaTextForUi()) {
            compositor->DrawTextLayout(D2D1::Point2F(left, y), layout.get(), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            return;
        }
        dc->DrawTextLayout(D2D1::Point2F(left, y), layout.get(), br,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    // Keep a short extension visible so "very-long-report-name.pdf" still reads as a PDF.
    size_t dot = text.find_last_of(L'.');
    std::wstring ext;
    std::wstring stem = text;
    if (dot != std::wstring::npos && dot > 0 && dot + 1 < text.size() &&
        (text.size() - dot) <= 12) {
        ext = text.substr(dot);
        stem = text.substr(0, dot);
    }
    const float extW = MeasureTextWidth(factory, fmt, ext);
    if (!ext.empty() && extW + 20.0f * scale < w) {
        draw_ellipsis(stem, x, w - extW);
        const D2D1_RECT_F ext_rc = D2D1::RectF(x + w - extW, y, x + w, y + h);
        // 短扩展名仍在原矩形内独立绘制，保留它的显示位置。
        if (DrawAutoTextLayout(compositor, fmt, br, ext, ext_rc, D2D1_DRAW_TEXT_OPTIONS_CLIP)) return;
        dc->DrawText(ext.c_str(), (UINT32)ext.size(), fmt, &ext_rc, br,
                     D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
        return;
    }
    draw_ellipsis(text, x, w);
}

// Main-window tab titles through LumaText, keeping the DirectWrite version's
// rule that a short extension stays visible when the stem is elided.
void DrawTabTitle(Compositor* compositor, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* br,
                  const std::wstring& text, float x, float y, float w, float h, float scale) {
    if (!compositor || !compositor->Dc() || !fmt || !br || text.empty() || w <= 1.0f || h <= 1.0f) return;
    IDWriteFactory2* factory = compositor->DwriteFactory();
    const auto luma = [&](const std::wstring& s, float left, float width, DWRITE_TEXT_ALIGNMENT alignment) {
        return width > 1.0f &&
            compositor->DrawLumaText(s, fmt, D2D1::RectF(left, y, left + width, y + h),
                                     br->GetColor(), D2D1::ColorF(0, 0.0f), alignment);
    };
    const size_t dot = text.find_last_of(L'.');
    if (factory && MeasureTextWidth(factory, fmt, text) > w && dot != std::wstring::npos && dot > 0 &&
        dot + 1 < text.size() && text.size() - dot <= 12) {
        const std::wstring ext = text.substr(dot);
        const float extW = MeasureTextWidth(factory, fmt, ext);
        if (extW + 20.0f * scale < w &&
            luma(text.substr(0, dot), x, w - extW, DWRITE_TEXT_ALIGNMENT_LEADING)) {
            // A little slack: the extension box came from DirectWrite widths.
            const float pad = 4.0f * scale;
            if (!luma(ext, x + w - extW - pad, extW + pad, DWRITE_TEXT_ALIGNMENT_TRAILING)) {
                const D2D1_RECT_F ext_rc = D2D1::RectF(x + w - extW, y, x + w, y + h);
                // 词干已经绘制，只补画扩展名，避免重复绘制词干。
                if (DrawAutoTextLayout(compositor, fmt, br, ext, ext_rc, D2D1_DRAW_TEXT_OPTIONS_CLIP)) return;
                compositor->Dc()->DrawText(ext.c_str(), (UINT32)ext.size(), fmt, &ext_rc, br,
                                           D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
            }
            return;
        }
    }
    if (luma(text, x, w, fmt->GetTextAlignment())) return;
    DrawTabTitle(compositor->Dc(), factory, fmt, br, text, x, y, w, h, scale, compositor);
}

// Edge-style: a title too long for its tab fades out over its last few
// pixels instead of ending in "...", so narrow tabs keep more of the name.
void DrawTabTitleFaded(Compositor* compositor, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* br,
                       const std::wstring& text, float x, float y, float w, float h, float scale) {
    if (!compositor || !compositor->Dc() || !fmt || !br || text.empty() || w <= 1.0f || h <= 1.0f) return;
    IDWriteFactory2* factory = compositor->DwriteFactory();
    ID2D1DeviceContext* dc = compositor->Dc();
    const float fullW = factory ? MeasureTextWidth(factory, fmt, text) : 0.0f;
    const float fade = std::min(20.0f * scale, w * 0.4f);
    ComPtr<ID2D1GradientStopCollection> stops;
    ComPtr<ID2D1LinearGradientBrush> mask;
    if (fullW > w && fmt->GetReadingDirection() == DWRITE_READING_DIRECTION_LEFT_TO_RIGHT) {
        const D2D1_GRADIENT_STOP s[] = {{0.0f, D2D1::ColorF(0, 0, 0, 1.0f)},
                                        {(w - fade) / w, D2D1::ColorF(0, 0, 0, 1.0f)},
                                        {1.0f, D2D1::ColorF(0, 0, 0, 0.0f)}};
        if (SUCCEEDED(dc->CreateGradientStopCollection(s, 3, &stops)) && stops.get())
            dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
                D2D1::Point2F(x, 0.0f), D2D1::Point2F(x + w, 0.0f)), stops.get(), &mask);
    }
    if (!mask.get()) {
        DrawTabTitle(compositor, fmt, br, text, x, y, w, h, scale);
        return;
    }
    dc->PushLayer(D2D1::LayerParameters1(D2D1::RectF(x, y, x + w, y + h), nullptr,
                                         D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(),
                                         1.0f, mask.get(), D2D1_LAYER_OPTIONS1_NONE), nullptr);
    // Laid out at full width so nothing trims; the layer clips and fades it.
    DrawTabTitle(compositor, fmt, br, text, x, y, fullW + 8.0f * scale, h, scale);
    dc->PopLayer();
}

void MakeBrush(ID2D1DeviceContext* dc, const D2D1_COLOR_F& c, ComPtr<ID2D1SolidColorBrush>& br) {
    if (!br.get()) dc->CreateSolidColorBrush(c, &br);
    else br->SetColor(c);
}
// Title button kinds (app::kTitleButtonIds order).
constexpr int kTitleButtonWin = 0, kTitleButtonLayout = 1, kTitleButtonSettings = 2, kTitleButtonTheme = 3,
              kTitleButtonAi = 4, kTitleButtonTray = 5, kTitleButtonKinds = 6;
struct TitleChrome {
    float chrome_left = 0.0f;
    float windows_left = 0.0f;   // the group's leftmost button (chrome_left - 14 DIP when it is empty)
    // The buttons share one pill, kept apart from the window controls.
    float group_left = 0.0f;
    float group_right = 0.0f;
    float cmd_left = 0.0f;
    float cmd_w = 0.0f;
    float cmd_top = 0.0f;
    float cmd_h = 0.0f;
    struct Slot { int kind = 0; float left = 0.0f; };
    std::array<Slot, kTitleButtonKinds> slots{};
    int count = 0;
    float button_w = 0.0f;
    std::array<float, kTitleButtonKinds> dividers{};   // x of each 1 DIP hairline
    int divider_count = 0;
};

// `buttons`: kinds left to right, -1 a divider (kept only between two buttons).
// 液态玻璃标题栏：三颗圆珠排得更紧（画廊约 34 DIP 一格）；经典样式保持 Win11 的 46 DIP。
// 液态玻璃：标题栏圆珠每格 32 DIP（与所有对话框右上角的圆珠同一间距）。
inline float CaptionCellDip(bool liquid) { return liquid ? 32.0f : 46.0f; }

TitleChrome MakeTitleChrome(float window_w, float scale, float title_h, const std::vector<int>& buttons,
                            float cell_dip = 46.0f) {
    TitleChrome c;
    const float ctrl_w = cell_dip * scale;
    c.chrome_left = window_w - ctrl_w * 3.0f;
    c.windows_left = c.group_left = c.group_right = c.cmd_left = c.chrome_left;
    const float cmd_pad = 8.0f * scale;
    c.cmd_top = cmd_pad;
    c.cmd_h = std::max(0.0f, title_h - cmd_pad * 2.0f);
    if (window_w < 600.0f * scale) return c;
    std::array<int, kTitleButtonKinds> kinds{};
    std::array<bool, kTitleButtonKinds> divider_before{};
    int n = 0;
    bool pending = false;
    for (const int kind : buttons) {
        if (kind < 0) { pending = n > 0; continue; }
        if (kind >= kTitleButtonKinds || n >= kTitleButtonKinds) continue;
        kinds[static_cast<size_t>(n)] = kind;
        divider_before[static_cast<size_t>(n)] = pending;
        pending = false;
        ++n;
    }
    const float group_pad = 2.0f * scale;
    c.group_right = c.chrome_left - 14.0f * scale;
    c.windows_left = c.group_left = c.cmd_left = c.group_right;
    if (n == 0) return c;
    c.button_w = 36.0f * scale;
    float x = c.group_right - group_pad;
    for (int i = n - 1; i >= 0; --i) {
        x -= c.button_w;
        c.slots[static_cast<size_t>(i)] = {kinds[static_cast<size_t>(i)], x};
        if (i > 0) {
            if (divider_before[static_cast<size_t>(i)]) {
                // A hairline where the spec has '|', with room on both sides so a hovered or selected
                // button's plate never touches it.
                constexpr float kDividerGap = 5.0f;
                x -= (kDividerGap + 1.0f) * scale;
                c.dividers[static_cast<size_t>(c.divider_count++)] = x;
                x -= kDividerGap * scale;
            } else {
                x -= 1.0f * scale;   // a 1 DIP gap between neighbours
            }
        }
    }
    c.count = n;
    c.windows_left = c.cmd_left = x;
    c.group_left = x - group_pad;
    return c;
}

constexpr float kSettingsNavW = 200.0f;
// 5: 快速预览, 6: 系统右键菜单, 7: 快捷键, 8: 增强包; 0 and 9-12 split the former 通用 page:
// 0 外观, 9 文件列表, 10 标签页与窗口, 11 启动与集成, 12 文件操作.
// 13 AI 与 MCP has no row (under 增强包); 14 AI 助手 follows 增强包.
// 16 界面布局 follows 外观 in the sidebar.
constexpr int kSettingsNavCount = 17;
// Liquid glass draws a slider's thumb as a clear bead that has almost no edge on a
// light sheet. Its outline, for a hairline ring: GlassWidget::Slider fits the
// library's 25-unit slider to the rail's height and centres the 21 x 11 bead at
// 16.5 + (w - 33) * position units.
inline D2D1_ROUNDED_RECT GlassSliderThumb(const D2D1_RECT_F& rail, float position) {
    const float k = (std::max)(0.01f, (rail.bottom - rail.top) / 25.0f);
    const float w = (rail.right - rail.left) / k;
    const float cx = rail.left + (16.5f + (std::max)(0.0f, w - 33.0f) * std::clamp(position, 0.0f, 1.0f)) * k;
    const float cy = (rail.top + rail.bottom) * 0.5f;
    return D2D1::RoundedRect(D2D1::RectF(cx - 10.5f * k, cy - 5.5f * k, cx + 10.5f * k, cy + 5.5f * k), 5.5f * k, 5.5f * k);
}
inline bool IsGeneralSettingsPage(int page) noexcept { return page == 0 || (page >= 9 && page <= 12) || page == kSettingsPageUiLayout; }
// Pages of the settings redesign: one centred column of row sheets (外观, 文件列表,
// 标签页与窗口, 启动与集成, 文件操作); each row an icon tile, title and description
// and one trailing control.
inline bool IsCentredSettingsPage(int page) noexcept { return page == 0 || (page >= 9 && page <= 12); }
// Sidebar order, top to bottom, in five groups (关于 3 sits at the bottom, 6 has no row).
constexpr int kSettingsNavOrder[] = {0, kSettingsPageUiLayout, 9, 10, 11, 12, 1, 5, 8, 14, 2, 7, 4};
constexpr int kSettingsNavGroupStart[] = {0, 2, 4, 6, 12};  // indexes into kSettingsNavOrder
constexpr int kSettingsNavGroups = 5;

// System folder groups shown under Settings > Exclusions: 0-4 follow
// index::kSystemExclusionGroups, 5-6 are always skipped by the index.
constexpr int kSystemGroupRows = 7;
constexpr int kSystemGroupConfigurable = 5;
inline pulse::l10n::StringId SystemGroupLabel(int group) {
    using I = pulse::l10n::StringId;
    static constexpr I kLabels[kSystemGroupRows] = {I::SystemGroupWindows, I::SystemGroupTemp,
                                    I::SystemGroupOld, I::SystemGroupProgramData,
                                    I::SystemGroupNodeModules, I::SystemGroupRecycle,
                                    I::SystemGroupComponents};
    return kLabels[group < 0 || group >= kSystemGroupRows ? 0 : group];
}
inline const wchar_t* SystemGroupDetail(int group) {
    static constexpr const wchar_t* kDetails[] = {
        L"C:\\Windows",
        L"Windows\\Temp \u00b7 AppData\\Local\\Temp \u00b7 INetCache \u00b7 CrashDumps",
        L"Windows.old \u00b7 $WINDOWS.~BT \u00b7 $Windows.~WS \u00b7 $WinREAgent",
        L"C:\\ProgramData",
        L"node_modules",
        L"$Recycle.Bin \u00b7 System Volume Information",
        L"WinSxS \u00b7 servicing"};
    static_assert(sizeof(kDetails) / sizeof(kDetails[0]) == kSystemGroupRows);
    return kDetails[group < 0 || group >= kSystemGroupRows ? 0 : group];
}
inline bool SystemGroupEnabled(const WindowViewModel& vm, int group) {
    return group >= kSystemGroupConfigurable || (vm.settings_index_system_groups & (1u << group)) != 0;
}
inline bool SystemGroupChipVisible(const WindowViewModel& vm, int group) {
    return SystemGroupEnabled(vm, group);
}

inline app::BuiltinMenuSurface PulseMenuSurface(const WindowViewModel& vm) {
    return vm.settings_context_tab == 1 ? app::BuiltinMenuSurface::Background
         : vm.settings_context_tab == 2 ? app::BuiltinMenuSurface::RowButtons
                                        : app::BuiltinMenuSurface::Item;
}
// Preview metrics (DIP), shared by layout and drawing.
inline constexpr float kPulsePreviewTitle = 24.0f, kPulsePreviewRow = 34.0f,
    kPulsePreviewSwatches = 34.0f, kPulsePreviewSeparator = 9.0f, kPulsePreviewPad = 5.0f;
// Hint line under the preview box ("drag to reorder").
inline constexpr float kPulsePreviewHint = 26.0f;
// Switch rows of the Pulse menu card (系统右键菜单 rows are kSysCtxRowDip).
inline constexpr float kPulseMenuRowDip = 48.0f;
inline const wchar_t* PulseMenuSideNote() {
    return l10n::Get(l10n::StringId::ThePreviewUsesTheSameDataAsTheRealMenuCommandsFromWindowsAnd).c_str();
}
inline const app::BuiltinMenuOrder& PulseMenuOrder(const WindowViewModel& vm) {
    return vm.settings_builtin_order[static_cast<size_t>(PulseMenuSurface(vm))];
}
inline bool PulseMenuOrderCustom(const WindowViewModel& vm, app::BuiltinMenuSurface surface) {
    const auto& order = vm.settings_builtin_order[static_cast<size_t>(surface)];
    return !order.empty() && app::NormalizeBuiltinMenuOrder(surface, order) != app::BuiltinMenuDefaultOrder(surface);
}
inline float PulseMenuPreviewHeight(const WindowViewModel& vm, float scale) {
    if (vm.settings_context_tab == 2) return (kPulsePreviewTitle + 56.0f + kPulsePreviewHint) * scale;
    float h = 2 * kPulsePreviewPad;
    for (const auto& r : app::BuiltinMenuVisibleRows(PulseMenuSurface(vm), vm.settings_builtin_hidden, PulseMenuOrder(vm))) {
        h += kPulsePreviewRow;
        if (r.row.item == app::BuiltinMenuItem::Tags) h += kPulsePreviewSwatches;
        if (r.separator_after) h += kPulsePreviewSeparator;
    }
    return (kPulsePreviewTitle + h + kPulsePreviewHint) * scale;
}
// The menu box inside l.pulse_preview (below the title, above the hint).
inline D2D1_RECT_F PulsePreviewBox(const D2D1_RECT_F& preview, float scale) {
    return D2D1::RectF(preview.left, preview.top + kPulsePreviewTitle * scale,
                       preview.right, preview.bottom - kPulsePreviewHint * scale);
}
inline int PulseMenuRowHit(const app::BuiltinMenuRow& row) {
    return row.fixed != app::BuiltinFixedRow::None ? kSettingsMenuFixedHit + static_cast<int>(row.fixed)
                                                   : kSettingsMenuRowHit + static_cast<int>(row.item);
}

// One preview row (the tag swatches belong to the 标签... row) or, on the
// row-buttons tab, one hover button.
struct PulsePreviewRow {
    app::BuiltinMenuRow row{};
    D2D1_RECT_F rect{};
    bool separator_after = false;
};
struct PulsePreviewLayout {
    std::vector<PulsePreviewRow> rows; // without the dragged row while dragging
    bool dragging = false;
    app::BuiltinMenuRow drag_row{};
    D2D1_RECT_F ghost{}, gap{};        // floating row; the slot it would land in
    app::BuiltinMenuOrder order;       // order a drop now would give
};
inline std::vector<PulsePreviewRow> LayoutPulsePreviewRows(const WindowViewModel& vm, const app::BuiltinMenuOrder& order,
                                                           const D2D1_RECT_F& box, float s) {
    std::vector<PulsePreviewRow> out;
    if (vm.settings_context_tab == 2) {
        const auto visible = app::BuiltinMenuVisibleRows(app::BuiltinMenuSurface::RowButtons, vm.settings_builtin_hidden, order);
        const auto row = D2D1::RectF(box.left + 8 * s, box.top + 12 * s, box.right - 8 * s, box.bottom - 12 * s);
        out.resize(visible.size());
        float bx = row.right - 28 * s;
        for (size_t k = visible.size(); k-- > 0;) {
            out[k] = { visible[k].row, D2D1::RectF(bx, row.top + 4 * s, bx + 24 * s, row.bottom - 4 * s), false };
            bx -= 26 * s;
        }
        return out;
    }
    float y = box.top + kPulsePreviewPad * s;
    const float x0 = box.left + 6 * s, x1 = box.right - 6 * s;
    for (const auto& v : app::BuiltinMenuVisibleRows(PulseMenuSurface(vm), vm.settings_builtin_hidden, order)) {
        const float h = (kPulsePreviewRow + (v.row.item == app::BuiltinMenuItem::Tags ? kPulsePreviewSwatches : 0.0f)) * s;
        out.push_back({ v.row, D2D1::RectF(x0, y, x1, y + h), v.separator_after });
        y += h;
        if (v.separator_after) y += kPulsePreviewSeparator * s;
    }
    return out;
}
// While a row is dragged, every landing place is tried and the one whose
// slot is nearest the floating row wins; the rows are laid out as that drop
// would leave them, so separators and groups preview truthfully.
inline PulsePreviewLayout LayoutPulsePreview(const WindowViewModel& vm, const D2D1_RECT_F& box, float s) {
    PulsePreviewLayout l;
    const auto surface = PulseMenuSurface(vm);
    const bool horizontal = vm.settings_context_tab == 2;
    l.order = app::NormalizeBuiltinMenuOrder(surface, PulseMenuOrder(vm));
    l.rows = LayoutPulsePreviewRows(vm, l.order, box, s);
    if (vm.settings_menu_drag < 0 || vm.settings_menu_drag >= app::kBuiltinMenuItemCount) return l;
    const auto dragged = static_cast<app::BuiltinMenuItem>(vm.settings_menu_drag);
    auto movable = [&](const PulsePreviewRow& r) { return r.row.fixed == app::BuiltinFixedRow::None && r.row.item < app::BuiltinMenuItem::Count; };
    const auto held = std::find_if(l.rows.begin(), l.rows.end(), [&](const PulsePreviewRow& r) { return movable(r) && r.row.item == dragged; });
    if (held == l.rows.end()) return l;
    app::BuiltinMenuOrder rest = l.order;
    rest.erase(std::remove(rest.begin(), rest.end(), dragged), rest.end());
    std::vector<app::BuiltinMenuItem> rest_visible;
    for (const auto& r : l.rows) if (movable(r) && r.row.item != dragged) rest_visible.push_back(r.row.item);
    if (rest_visible.empty()) return l;
    const float size = horizontal ? held->rect.right - held->rect.left : held->rect.bottom - held->rect.top;
    const float lo = horizontal ? box.left : box.top, hi = horizontal ? box.right : box.bottom;
    const float start = std::clamp(vm.settings_menu_drag_pos - vm.settings_menu_drag_grab, lo, std::max(lo, hi - size));
    float best = 1e30f;
    for (size_t p = 0; p <= rest_visible.size(); ++p) {
        app::BuiltinMenuOrder candidate = rest;
        auto at = p < rest_visible.size() ? std::find(candidate.begin(), candidate.end(), rest_visible[p])
                                          : std::find(candidate.begin(), candidate.end(), rest_visible.back()) + 1;
        candidate.insert(at, dragged);
        auto rows = LayoutPulsePreviewRows(vm, candidate, box, s);
        const auto slot = std::find_if(rows.begin(), rows.end(), [&](const PulsePreviewRow& r) { return movable(r) && r.row.item == dragged; });
        if (slot == rows.end()) continue;
        const float d = std::abs((horizontal ? slot->rect.left : slot->rect.top) - start);
        if (d >= best) continue;
        best = d;
        l.order = std::move(candidate);
        l.gap = slot->rect;
        l.drag_row = slot->row;
        rows.erase(slot);
        l.rows = std::move(rows);
    }
    l.dragging = true;
    l.ghost = horizontal ? D2D1::RectF(start, l.gap.top, start + size, l.gap.bottom)
                         : D2D1::RectF(l.gap.left, start, l.gap.right, start + size);
    return l;
}

} // namespace

// Settings page geometry, shared by drawing and hit testing. Kept out of the
// anonymous namespace so MakeSettingsLayout (ui_settings_layout.cpp) exists
// once instead of being compiled into every settings file.
// 外观 › 主题色: the swatch row (settings_appearance_layout.h, kAccentSwatchDot).
constexpr int kAccentSwatchCount = 10;
struct SettingsLayout {
    float content_radius = 0.0f;  // actual glass pane radius in scaled pixels; zero for flat settings
    D2D1_ROUNDED_RECT ContentMask() const {
        constexpr float rim = 1.0f;
        const float r = (std::max)(0.0f, content_radius - rim);
        return D2D1::RoundedRect(D2D1::RectF(content.left + rim, content.top + rim,
            content.right - rim, content.bottom - rim), r, r);
    }
    D2D1_RECT_F search_box{}, nav_toggle{};
    int nav_toggle_mode = 0;  // 0 wide window (persisted fold), 1 narrow (session open)
    D2D1_RECT_F search_clear{}, search_empty_clear{};
    std::vector<D2D1_RECT_F> search_results;
    // Rows of vm.settings_items; only Pulse's own commands (group 5) are laid
    // out. Windows and other software are managed on 系统右键菜单 (page 6).
    std::vector<D2D1_RECT_F> context_rows;
    // Three columns like 系统右键菜单: pulse_tabs is the left card with the
    // surfaces (pulse_tab) under group label pulse_group[0]; pulse_card the
    // switch list (head, presets 3 = 自定义 display only, fixed rows);
    // pulse_side the live preview card, present on wide pages only.
    D2D1_RECT_F pulse_card{}, pulse_restore{}, pulse_preset[4]{}, pulse_tabs{}, pulse_tab[3]{},
        pulse_fixed[2]{}, pulse_preview{}, pulse_order_reset{};
    D2D1_RECT_F pulse_group[2]{}, pulse_head{}, pulse_rows_top{}, pulse_side{}, pulse_side_tab{},
        pulse_side_note{};
    // The left card's last row, under pulse_group[1]: where the entries of
    // Windows and other software went (opens page 6).
    D2D1_RECT_F context_system_hint{};
    // Toggle under the left card's Windows hint: label the menu's icon strip.
    D2D1_RECT_F context_icon_style_row{};
    D2D1_RECT_F context_open_with_mru_row{}, context_open_with_mru_choice{};
    D2D1_RECT_F duplicate_options{};
    D2D1_RECT_F section[8]{}, group[8]{}, footer{};
    // General pages (IsGeneralSettingsPage): the title of each section[i], the
    // tinted bands behind dependent rows, and the dividers between rows.
    l10n::StringId section_title[8]{};
    int section_count = 0;
    // Wide general pages put each section's title in a column left of its card
    // (chrome_surfaces_mockup.html, E): section[i] is then that column block, with
    // its tile, title and description; section_rule[i] is the line above it (0: none).
    bool section_side = false;
    D2D1_RECT_F section_tile[8]{}, section_name[8]{}, section_desc[8]{};
    D2D1_RECT_F section_hint[8]{};   // 界面布局: kbd keys / per-mode defaults under the description
    float section_rule[8]{};
    std::vector<D2D1_RECT_F> glass_tiles;
    int section_rows[8]{};
    std::vector<D2D1_RECT_F> child_bands;
    std::vector<D2D1_RECT_F> dividers;      // left, top (= y), right; bottom unused
    // Sidebar group headings (empty when the sidebar is too short or compact)
    // and the thin separators used instead.
    D2D1_RECT_F nav_group_label[kSettingsNavGroups]{};
    D2D1_RECT_F nav_separator[kSettingsNavGroups]{};
    // 主题色 › 自定义: the button, the preview row and the three slider rows.
    D2D1_RECT_F accent_custom_button{}, accent_custom_head{}, accent_custom_swatch{};
    D2D1_RECT_F accent_slider_row[3]{}, accent_slider_cells[3][3]{};
    // 关于与诊断 › 新手提示.
    D2D1_RECT_F tips_card{};
    D2D1_RECT_F theme_row{}, theme_tile[3]{}, effect_choice{}, language_choice{};
    D2D1_RECT_F theme_pack_card{}, theme_pack_choice{};  // 主题包 dropdown (settings index 14)
    D2D1_RECT_F icon_theme_card{}, icon_theme_choice{};  // 图标主题 dropdown (settings index 15)
    // 界面布局 (kSettingsPageUiLayout): starting-point cards and their previews,
    // the diff bar (chips, 恢复), segment rows (sidebar, commands, address,
    // density, view), toggle rows (LayoutPanelToggle order, then 按钮文字) and
    // the title-button list (row, up, down, switch or remove).
    D2D1_RECT_F uil_start_row{}, uil_card[3]{}, uil_preview[3]{}, uil_diff_row{}, uil_restore{};
    std::vector<D2D1_RECT_F> uil_chip;
    D2D1_RECT_F uil_seg_card[5]{}, uil_seg[5][3]{};
    D2D1_RECT_F uil_toggle_row[9]{};
    D2D1_RECT_F uil_tb_row[12]{}, uil_tb_up[12]{}, uil_tb_down[12]{}, uil_tb_switch[12]{};
    D2D1_RECT_F uil_tb_warn{}, uil_tb_actions{}, uil_tb_add{}, uil_tb_reset{};
    int uil_tb_count = 0;
    D2D1_RECT_F uil_back{};                                   // 回到文件夹看效果
    D2D1_RECT_F uil_lite_card{}, uil_lite[2]{}, uil_tray_card{}, uil_tray[2]{}, uil_labels_card{}, uil_labels[2]{};
    D2D1_RECT_F uil_side_card{}, uil_side[2]{};  // 侧边栏位置
    D2D1_RECT_F uil_full_card{}, uil_full[2]{};  // 侧边栏通顶
    D2D1_RECT_F uil_cards_card{}, uil_cards[2]{};  // 面板做成卡片
    D2D1_RECT_F uil_addr_title_card{}, uil_addr_title[2]{};  // 标题式地址栏
    D2D1_RECT_F uil_details_card{}, uil_details[2]{};  // 详情窗格位置
    D2D1_RECT_F uil_ext_card{}, uil_ext[2]{};          // 扩展面板位置
    D2D1_RECT_F uil_cmd_card{}, uil_cmd[2]{};          // 命令栏位置
    D2D1_RECT_F uil_size_card[3]{}, uil_size_row[3][3]{};  // 尺寸: sidebar, row, search sliders
    D2D1_RECT_F uil_tablayout_card{}, uil_tablayout[4]{}, uil_tabrows_card{}, uil_tabrows[3]{};
    D2D1_RECT_F uil_cmp_card{}; float uil_cmp_y[13]{}; float uil_cmp_x[5]{};   // 三套对比: row tops, column edges
    D2D1_RECT_F uil_tbc_row{}, uil_tbc_button{}, uil_tbc_toggle[3]{};
    D2D1_RECT_F uil_pf_row[3]{}, uil_pf_button[4]{}, uil_pf_text{};
    D2D1_RECT_F performance_row{}, disclosure[4]{}, filename_status{};
    D2D1_RECT_F startup_lead{}, startup_overview[3]{}, startup_restore_row{}, startup_restore_button{};
    StartupDialogInfoLayout startup_dialog_info;
    D2D1_RECT_F dialog_badge{};
    D2D1_RECT_F dialog_toggle_row{}, dialog_scope_button{}, dialog_export_button{}, dialog_retry_button{};
    D2D1_RECT_F dialog_management_section{}, dialog_management_intro{}, dialog_management_status{};
    D2D1_RECT_F dialog_bundle_row{}, dialog_application_row{}, dialog_actions_row{}, dialog_empty_row{};
    D2D1_RECT_F dialog_managed_application_row{}, dialog_selected_application_row{}, dialog_managed_launch_row{}, dialog_managed_admin_row{};
    D2D1_RECT_F dialog_auto_enable{}, dialog_auto_disable{};
    D2D1_RECT_F dialog_bundle_button{}, dialog_application_button{}, dialog_launch_button{}, dialog_admin_button{}, dialog_refresh_button{};
    std::vector<D2D1_RECT_F> dialog_session_rows, dialog_disable_buttons, dialog_history_rows;
    std::vector<std::pair<D2D1_RECT_F, int>> dialog_history_groups;  // caption row, DialogTakeoverRow::group
    std::vector<D2D1_RECT_F> dialog_history_delete_buttons;  // one per row; empty for rows that cannot be deleted
    D2D1_RECT_F dialog_clear_button{};
    D2D1_RECT_F dialog_api_test_row{}, dialog_api_test_button{};
    D2D1_RECT_F dialog_exclusions_row{}, dialog_exclusions_add_button{};           // 不接管的软件 heading + 添加软件
    std::vector<D2D1_RECT_F> dialog_exclusion_rows, dialog_exclusion_remove_buttons;  // one per listed program
    D2D1_RECT_F dialog_feedback_row{}, dialog_feedback_button{};
    D2D1_RECT_F dialog_history_heading{}, dialog_history_note{};
    D2D1_RECT_F integration_card{}, integration_status{}, integration_summary{}, integration_hint{};
    D2D1_RECT_F integration_retry{}, integration_restore{};
    D2D1_RECT_F integration_section{}, integration_badge{}, integration_bar{}, integration_list_head{};
    D2D1_RECT_F integration_chip[4]{};
    D2D1_RECT_F integration_choice[3]{};
    D2D1_RECT_F integration_segments[3][4]{};
    D2D1_RECT_F integration_cover[3]{}, integration_options_head{}, integration_try{}, integration_hint_text{}, integration_hint_action{};
    float integration_text_right = 0.0f;
    // Quick Look page: 预览方式 (hover card or Space) and the hover delay.
    D2D1_RECT_F trigger_section{}, trigger_row{}, trigger_choice[2]{}, hover_delay_row{}, hover_delay_choice[3]{};
    D2D1_RECT_F hover_size_row{}, hover_size_choice[4]{};  // 卡片尺寸: 小 / 中 / 大 / 特大
    D2D1_RECT_F hold_row{}, hold_choice[4]{};              // 按住预览: 关 / 0.3 / 0.5 / 0.8 秒
    // 预览窗口: the size it opens at, 记住我拖出来的大小, Space and loop.
    D2D1_RECT_F window_section{}, preview_size_row{}, preview_size_choice[5]{}, preview_remember_row{};
    D2D1_RECT_F space_row{}, space_choice[2]{}, loop_row{}, loop_choice[3]{};
    // Quick Look page: formats, source legend and system extensions.
    D2D1_RECT_F preview_section{}, preview_group{}, preview_formats{}, preview_legend{}, preview_legend_note{};
    D2D1_RECT_F preview_header_title{}, preview_header_summary{};
    D2D1_RECT_F preview_legend_chip[3]{}, preview_codec_section{}, preview_codec_group{}, preview_codec_hint{}, pack_section{};
    D2D1_RECT_F preview_codec_text[kPreviewCodecCount]{}, preview_codec_badge[kPreviewCodecCount]{};
    D2D1_RECT_F preview_codec_row[kPreviewCodecCount]{}, preview_codec_button[kPreviewCodecCount]{};
    // 预览增强包 page (5), see LayoutSettingsPacks.
    D2D1_RECT_F pack_update_all{}, pack_manage{}, pack_native_settings{}, native_settings_content{};
    D2D1_RECT_F native_empty_store{};  // page 15 empty state: "Browse store" button
    D2D1_RECT_F native_store_crumb{}; // page 15: "‹ 扩展商店" back to the store
    float native_header_scroll_max = 0.0f; // page 15: how far the package header can scroll away
    struct DetailHeader { // Shared by store details and focused plugin pages.
        static constexpr int kMaxTabs = 10;
        bool on = false;
        D2D1_RECT_F crumb{}, crumb_name{}, icon{}, name{}, sub{}, badges[3]{}, status_pill{},
            tabs[kMaxTabs]{}, install_button{}, enable{}, enable_label{}, more{};
        int tab_count = 0;
        l10n::StringId tab_labels[kMaxTabs]{};
        std::wstring tab_titles[kMaxTabs]{};
        int tab_actions[kMaxTabs]{};
    };
    DetailHeader native_head;
    D2D1_RECT_F page_heading{};
    D2D1_RECT_F store_tabs[3]{}, store_refresh{}, store_install_file{}, store_developer{}, store_cancel{}, store_state{},
        store_trust{}, store_notice{}, store_restart{}, store_restart_button{}, store_notice_button{}, store_notice_surface{}, store_restart_surface{},
        store_manage{}, store_section{}, store_empty{},
        store_community_section{};
    struct StoreCard {
        D2D1_RECT_F bounds{}, icon{}, name{}, publisher{}, summary{}, version{}, status{}, button{};
        D2D1_RECT_F enabled_badge{}, settings{}; // "设置": installed extensions that provide a settings page
        bool feature = false;   // laid out full width at the top of its section
    };
    std::vector<StoreCard> store_items;
    // Browse extras (settings_layout_store.h): search, chips, loading blocks, the
    // failed card and official pack cards.
    D2D1_RECT_F store_search{}, store_chips[ExtensionStoreView::kCategoryCount]{}, store_skeleton[4]{}, store_failed{}, store_failed_retry{},
        store_failed_sources{}, store_official_hint{}, store_community_card{}, store_no_match{};
    struct StorePack {
        int pack = 0; // 0 images, 1 RAW, 2 FFmpeg, 3 content search, 4 AI
        D2D1_RECT_F bounds{}, icon{}, name{}, publisher{}, summary{}, meta{}, state{}, button{}, secondary{}, progress{};
    };
    std::vector<StorePack> store_packs;
    // 发现's 精选 banner: the slide on screen is its item's own full-width card (the
    // store_generic_quick or store_showcases entry marked banner, its surface down to
    // the foot); the foot holds its place (精选 · 2 / 3), ‹, a dot per slide and ›.
    struct StoreFeatured {
        bool on = false;
        int item_index = -1;  // the slide on screen, in settings_store_view.items
        D2D1_RECT_F bounds{}, label{}, prev{}, next{};
        std::vector<D2D1_RECT_F> dots;
    };
    StoreFeatured store_featured;
    struct GenericQuickControlRect {
        D2D1_RECT_F bounds{};
        int action = -1;
        int row = 0;
        int kind = 0;
        bool disabled = false;
    };
    struct GenericQuickCard {
        StoreCard card;
        int item_index = -1;
        int quick_index = -1;
        bool banner = false;  // the 精选 slide on screen, not a card of its list
        D2D1_RECT_F section{}, title{}, saved{}, preview{}, preview_caption{}, preview_menu{};
        std::vector<D2D1_RECT_F> rows;
        std::vector<GenericQuickControlRect> controls;
    };
    std::vector<GenericQuickCard> store_generic_quick;
    // 发现: a plugin without quick settings to show (not installed, or none declared), full width
    // in its list like a quick-settings card: its header, its description and highlights, and a
    // sketch of what it does (store_view::ShowcaseKind) on a stage beside them.
    struct StoreShowcase {
        StoreCard card;
        int item_index = -1;
        int kind = 0;
        bool banner = false;  // the 精选 slide on screen, not a card of its list
        D2D1_RECT_F section{}, intro_title{}, intro{}, highlights_title{}, stage{}, stage_caption{}, art{};
        std::vector<D2D1_RECT_F> highlights;
    };
    std::vector<StoreShowcase> store_showcases;
    // Generic extension showcase / detail page (non-7zip items in vm.settings_store_view).
    struct ExtensionDetail : DetailHeader {
        D2D1_RECT_F body{}, side{};
        D2D1_RECT_F desc_label{}, desc_card{}, desc_text{};
        // Context-menu showcase from the plugin's own quickSettings menu preview (any plugin).
        int showcase_quick = -1;
        D2D1_RECT_F showcase_label{}, showcase_card{}, showcase_caption{}, showcase_menu{};
        D2D1_RECT_F highlights_label{}, highlights_card{};
        std::vector<D2D1_RECT_F> highlight_rows;
        D2D1_RECT_F tags_label{}, tags_card{};
        std::vector<D2D1_RECT_F> tag_chips;
        D2D1_RECT_F facts_card{}, facts_title{}, fact_homepage{}, fact_source{};
        std::vector<D2D1_RECT_F> fact_keys, fact_values, fact_rows;
        D2D1_RECT_F perms_card{}, perms_title{};
        std::vector<D2D1_RECT_F> perm_rows;
        // About tab
        D2D1_RECT_F groups[1]{}, about_rows[6]{}, about_keys[6]{}, about_values[6]{};
        D2D1_RECT_F about_source{}, about_homepage{};
        D2D1_RECT_F history_label{}, history_card{};
        std::vector<D2D1_RECT_F> history_versions, history_notes, history_current, history_rows;
    } ext_detail;
    struct InstalledCard {
        D2D1_RECT_F bounds{}, icon{}, name{}, id{}, version{}, publisher{}, badge{}, native_code{}, status{}, notice{};
        D2D1_RECT_F enable{}, disable{}, more{}, settings{};
    };
    std::vector<InstalledCard> installed_items;
    // 增强包 page, 搜索: the 内容搜索 module and the planned OCR one.
    D2D1_RECT_F pack_search_section{}, pack_content_card{}, pack_content_badge{}, pack_content_enable{},
        pack_content_primary{}, pack_content_update{}, pack_content_notice{};
    D2D1_RECT_F pack_ocr_card{}, pack_ocr_badge{}, pack_ocr_enable{}, pack_ocr_primary{}, pack_ocr_update{},
        pack_ocr_notice{};
    // 增强包 page, AI: the AI pack (MCP server and, later, the assistant).
    D2D1_RECT_F pack_ai_section{}, pack_ai_card{}, pack_ai_badge{}, pack_ai_enable{}, pack_ai_primary{},
        pack_ai_update{}, pack_ai_notice{};
    float pack_ai_desc_h = 0.0f;
    float pack_content_desc_h = 0.0f, pack_ocr_desc_h = 0.0f;   // 增强包 page: 全部更新; 快速预览 page: 管理增强包
    D2D1_RECT_F pack_summary{}, pack_open{}, pack_media_section{}, pack_card{}, pack_badge{}, pack_enable{},
        pack_primary{}, pack_update{}, pack_notice{}, pack_advanced_section{}, pack_custom_row{}, pack_path_row{},
        pack_detect{}, pack_browse{}, pack_remove_row{}, pack_group{}, pack_note{}, pack_source_group{}, pack_source_status{},
        pack_auto_update_row{};
    // 增强包 > 高级 > 下载源 (row and drop-down), and the 测速 card under 高级.
    D2D1_RECT_F pack_dl_row{}, pack_dl_choice{}, pack_speed_card{}, pack_speed_button{}, pack_speed_list{},
        pack_speed_row[3]{};
    float pack_desc_h = 0.0f;
    // The image pack card (same parts as the FFmpeg one).
    D2D1_RECT_F pack_images_section{}, pack_images_card{}, pack_images_badge{}, pack_images_enable{},
        pack_images_primary{}, pack_images_update{}, pack_images_notice{};
    float pack_images_desc_h = 0.0f;
    D2D1_RECT_F pack_raw_card{}, pack_raw_badge{}, pack_raw_enable{}, pack_raw_primary{}, pack_raw_update{}, pack_raw_notice{};
    float pack_raw_desc_h = 0.0f;
    D2D1_RECT_F content_header{}, content_types{}, content_pause{}, content_options{}, content_rebuild{}, content_empty{};
    D2D1_RECT_F body{};
    D2D1_RECT_F nav{};
    D2D1_RECT_F content{};
    D2D1_RECT_F nav_row[kSettingsNavCount]{};
    // 右键菜单 (page 2): intro and the layer cards, 0 = Pulse 右键菜单 (current),
    // 1 = 系统右键菜单; page 6 has its own (sysctx.local_card / system_card).
    D2D1_RECT_F ctx_intro{}, ctx_layer[2]{};
    SysCtxLayout sysctx;  // page 6, see LayoutSettingsSysCtx
    ShortcutsLayout shortcuts;  // page 7, see LayoutSettingsShortcuts
    AiPageLayout ai;            // kSettingsPageAi, see LayoutSettingsAi
    AssistantPageLayout assistant;   // kSettingsPageAssistant, see LayoutSettingsAssistant
    D2D1_RECT_F accent_card{};
    D2D1_RECT_F accent_picker{};
    D2D1_RECT_F accent_swatch[kAccentSwatchCount]{};  // 外观 › 主题色 swatches (bloom dots kAccentSwatchDot)
    D2D1_RECT_F effect_card{};
    D2D1_RECT_F effect_row[kWindowEffectCount]{};
    D2D1_RECT_F glass_style{}, glass_preset[4]{}, glass_rate{}, glass_rates[4]{}, glass_switches[4]{}, glass_advanced{};
    D2D1_RECT_F glass_slider[7]{}, glass_cells[7][3]{};
    D2D1_RECT_F menu_acrylic_row{};
    D2D1_RECT_F density_card{};
    D2D1_RECT_F list_style_row[11]{}; D2D1_RECT_F folder_look_row{}, folder_look_tile[8]{};
    D2D1_RECT_F folder_glass_card{}, folder_glass_row[3]{};  // 卡片式文件夹 › 玻璃
    // 修改时间提示: the style picker; range, colors and switches while it is on.
    D2D1_RECT_F mtime_style_card{}, mtime_style_row[4]{};
    D2D1_RECT_F mtime_range_card{}, mtime_range_row[4]{};
    D2D1_RECT_F mtime_palette_card{}, mtime_palette_row[6]{};
    D2D1_RECT_F mtime_toggle_row[5]{};   // fade, bold, folders, other views, flash
    D2D1_RECT_F sync_row[2]{};           // OneDrive, SVN
    // 鼠标与选择: open mode; name band and hover selection while single-click; check boxes.
    D2D1_RECT_F click_open_card{}, click_open_row[2]{};
    D2D1_RECT_F double_click_interval_card{}, double_click_interval_choice{};
    D2D1_RECT_F name_highlight_card{}, name_highlight_row[2]{};
    D2D1_RECT_F hover_select_row{}, item_checkbox_row{};
    D2D1_RECT_F density_row[3]{};
    D2D1_RECT_F folder_sort_card{};
    D2D1_RECT_F folder_sort_row[3]{};
    D2D1_RECT_F home_folder_card{};
    D2D1_RECT_F home_folder_choose{};
    D2D1_RECT_F home_folder_reset{};
    D2D1_RECT_F startup_open_card{};
    D2D1_RECT_F startup_open_row[2]{};
    D2D1_RECT_F notify_icon_card{};
    D2D1_RECT_F notify_icon_row[3]{};
    D2D1_RECT_F tab_active_style_card{}, tab_active_style_choices[2]{};
    D2D1_RECT_F tab_layout_card{}, tab_layout_choices[3]{}, tab_rows_card{}, tab_rows_choices[3]{};
    D2D1_RECT_F new_tab_open_card{};
    D2D1_RECT_F new_tab_open_row[2]{};
    D2D1_RECT_F open_pulse_icon_card{};
    D2D1_RECT_F open_pulse_icon_row[3]{};
    D2D1_RECT_F new_window_shows_card{};
    D2D1_RECT_F new_window_shows_row[3]{};
    D2D1_RECT_F arrange_minimized_row{};
    D2D1_RECT_F arrange_gap_card{};
    D2D1_RECT_F arrange_gap_row[2]{};
    D2D1_RECT_F external_open_card{};
    D2D1_RECT_F external_open_row[3]{};
    D2D1_RECT_F close_last_tab_row{};
    D2D1_RECT_F close_tab_double_click_row{};
    D2D1_RECT_F sidebar_new_tab_row{};
    D2D1_RECT_F dim_inactive_panes_row{};
    D2D1_RECT_F confirm_delete_row{};
    D2D1_RECT_F start_in_tray_row{};
    D2D1_RECT_F text_render_card{};
    D2D1_RECT_F text_render_row[3]{};
    D2D1_RECT_F ui_font_size_card{};
    D2D1_RECT_F ui_font_size_row[4]{};
    D2D1_RECT_F tray_icon_card{};
    D2D1_RECT_F tray_icon_row[3]{};
    D2D1_RECT_F shelf_shake_row{};
    D2D1_RECT_F shelf_sensitivity_card{};
    D2D1_RECT_F shelf_sensitivity_row[3]{};
    D2D1_RECT_F shelf_position_card{};
    D2D1_RECT_F shelf_position_row[3]{};
    D2D1_RECT_F shelf_auto_hide_row{};
    D2D1_RECT_F language_card{};
    D2D1_RECT_F language_segment[3]{};
    D2D1_RECT_F wallpaper_card{};
    D2D1_RECT_F wallpaper_preview{};
    D2D1_RECT_F wallpaper_choose{};
    D2D1_RECT_F wallpaper_clear{};
    D2D1_RECT_F wallpaper_look_card{};
    D2D1_RECT_F wallpaper_look_row[3]{};
    D2D1_RECT_F wallpaper_blur_card{};
    D2D1_RECT_F wallpaper_blur_row[3]{};
    D2D1_RECT_F frame_look_card{};     // 窗口效果 › 侧边栏与标题栏
    D2D1_RECT_F frame_look_row[3]{};
    D2D1_RECT_F startup_row[3]{};
    D2D1_RECT_F hidden_files_row{};
    D2D1_RECT_F protected_files_row{};
    D2D1_RECT_F pinned_names_row{};
    D2D1_RECT_F alias_mark_row{};
    D2D1_RECT_F tree_sticky_row{};
    D2D1_RECT_F scroll_past_end_row{};
    D2D1_RECT_F thumb_cache_row{};     // 缩略图缓存: usage bar and 清除缓存
    D2D1_RECT_F thumb_cache_button{};
    D2D1_RECT_F vertical_tabs_row{};
    D2D1_RECT_F tray_hide_row{};
    D2D1_RECT_F lan_discovery_row{}, network_recent_row{}, hidden_shares_row{};
    D2D1_RECT_F recent_items_row{};
    D2D1_RECT_F lan_cache_card{}, lan_cache_row[3]{};
    D2D1_RECT_F network_clear_row{}, network_clear_button{};
    D2D1_RECT_F hints_row{};
    D2D1_RECT_F hints_reset_row{};
    D2D1_RECT_F hints_reset_button{};
    D2D1_RECT_F blank_click_row{};
    D2D1_RECT_F blank_click_choice[3]{};
    D2D1_RECT_F win_e_row{};
    D2D1_RECT_F this_pc_row{};
    D2D1_RECT_F recycle_bin_row{};
    D2D1_RECT_F explorer_windows_row{};
    D2D1_RECT_F folders_compat_row{};
    D2D1_RECT_F default_manager_row{};
    D2D1_RECT_F shell_tags_row{};
    D2D1_RECT_F change_tracking_row{}, change_days_row{}, change_days[3]{};
    D2D1_RECT_F search_pinyin_row{};
    D2D1_RECT_F search_master_section{}, search_master_row{};
    D2D1_RECT_F global_search_row{}, global_search_hotkey_row{}, global_search_hotkey_button{};
    D2D1_RECT_F global_search_double_ctrl_row{}, global_search_gap_card{}, global_search_gap[3]{};
    D2D1_RECT_F global_search_apps_row{}, global_search_apps_first_row{}, dialog_jump_row{}, dialog_jump_auto_row{}, dialog_adaptive_row{};
    D2D1_RECT_F jump_history_row{}, jump_history_clear{};
    D2D1_RECT_F content_index_row{};
    D2D1_RECT_F index_info{};
    D2D1_RECT_F index_status{};
    D2D1_RECT_F index_path{};
    D2D1_RECT_F index_action[3]{};
    std::vector<D2D1_RECT_F> index_volume_rows;
    D2D1_RECT_F index_exclude_action{};
    D2D1_RECT_F index_exclude_empty{};
    // System folder switch: card spans the switch row, chips, group rows and
    // the user's exclusion rows below them.
    D2D1_RECT_F index_system_card{}, index_system_row{}, index_system_more{};
    D2D1_RECT_F index_system_chip[kSystemGroupRows]{};
    D2D1_RECT_F index_system_group[kSystemGroupRows]{};
    std::vector<D2D1_RECT_F> index_exclude_rows;
    std::vector<D2D1_RECT_F> index_exclude_remove;
    D2D1_RECT_F network_action[2]{};
    std::vector<D2D1_RECT_F> network_rows;
    std::vector<D2D1_RECT_F> network_remove;
    D2D1_RECT_F about_card{};
    D2D1_RECT_F apps_card{};
    D2D1_RECT_F apps_row[2]{};  // LumenPDF, LumaShot
    D2D1_RECT_F diagnostics_card{};
    D2D1_RECT_F diagnostics_perf{};
    D2D1_RECT_F diagnostics_action[3]{};
    D2D1_RECT_F transfer_card{};       // 备份与迁移
    D2D1_RECT_F transfer_action[3]{};  // export, import, restore / restart (empty: hidden)
    D2D1_RECT_F update_card{};
    D2D1_RECT_F update_action[2]{};
    D2D1_RECT_F update_auto_row{};  // empty when this build has no updater
    D2D1_RECT_F about_action[2]{};
    D2D1_RECT_F release_card{};
    D2D1_RECT_F release_all{};
    std::vector<D2D1_RECT_F> release_rows;
    D2D1_RECT_F release_body{};
    D2D1_RECT_F dup_scope[3]{};
    D2D1_RECT_F dup_browse{};
    D2D1_RECT_F dup_scan{};
    D2D1_RECT_F dup_cancel{};
    D2D1_RECT_F dup_min_size[3]{};
    std::vector<D2D1_RECT_F> dup_drives;
    D2D1_RECT_F dup_progress{};
    D2D1_RECT_F dup_delete_all{};
    std::vector<D2D1_RECT_F> dup_group_cards;
    std::vector<D2D1_RECT_F> dup_keep;
    std::vector<int> dup_keep_group;
    std::vector<int> dup_keep_file;
    std::vector<D2D1_RECT_F> dup_open;
    std::vector<int> dup_open_group;
    std::vector<int> dup_open_file;
    std::vector<D2D1_RECT_F> dup_group_delete;
    float content_origin = 0.0f;
    float content_h = 0.0f;
};

SettingsLayout MakeSettingsLayout(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                  float scale, float title_h, float status_h,
                                  const glass::Painter* painter);

namespace {

std::wstring FileNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

bool VisibleInContent(const D2D1_RECT_F& rc, const D2D1_RECT_F& content, float pad = 0.0f) {
    return rc.bottom > content.top - pad && rc.top < content.bottom + pad;
}

// Settings > About: label/value rows fill column-major into two columns on wide cards.
constexpr float kAboutTwoColumnMinDip = 680.0f;
constexpr float kAboutRowDip = 26.0f;
bool AboutTwoColumns(float card_w, float scale) {
    return card_w >= kAboutTwoColumnMinDip * scale;
}
size_t AboutRowLines(const WindowViewModel& vm, float card_w, float scale) {
    const size_t n = vm.settings_about_rows.size();
    return AboutTwoColumns(card_w, scale) ? (n + 1) / 2 : n;
}

// Release-note body text starts 30 DIP into the row and keeps 16 DIP on the right.
constexpr float kReleaseTextInsetDip = 30.0f;
constexpr float kReleaseTextRightDip = 16.0f;
constexpr float kReleaseLineGapDip = 6.0f;
float ReleaseTextWidth(float row_w, float scale) {
    return (std::max)(40.0f * scale, row_w - (kReleaseTextInsetDip + kReleaseTextRightDip) * scale);
}
float ReleaseLineHeight(const glass::Painter* painter, const std::wstring& line, float width,
                        float scale) {
    const float h = painter ? painter->MeasureWrappedCaptionHeight(line, width) : 0.0f;
    return h > 0.0f ? h : 20.0f * scale;
}

// Tagged release notes (release_note_tags.h): a badge column in front of the
// tagged items, headings in the section style with room above them, and a row
// of per-tag counts under the summary line. Layout and painting both measure
// through MeasureReleaseLine, so the expanded body is as tall as what is drawn.
constexpr float kReleaseHeadingGapDip = 8.0f;
constexpr float kReleaseBadgeHeightDip = 18.0f;
constexpr float kReleaseBadgeGapDip = 8.0f;
constexpr float kReleaseLegendHeightDip = 28.0f;

struct ReleaseTagSummary {
    int count[kReleaseTagCount]{};
    const std::wstring* label[kReleaseTagCount]{};  // first label of each tag
    bool any = false;
};

inline ReleaseTagSummary SummarizeReleaseTags(const ReleaseNoteView& note) {
    ReleaseTagSummary summary;
    for (size_t k = 0; k < note.tags.size() && k < note.tag_labels.size(); ++k) {
        const int tag = static_cast<int>(note.tags[k]);
        if (tag <= 0 || tag >= kReleaseTagCount) continue;
        if (summary.count[tag]++ == 0) summary.label[tag] = &note.tag_labels[k];
        summary.any = true;
    }
    return summary;
}

inline bool ReleaseLineTagged(const ReleaseNoteView& note, size_t k) {
    return k < note.tags.size() && note.tags[k] != ReleaseTag::None && k < note.tag_labels.size();
}

inline bool ReleaseLineHeading(const ReleaseNoteView& note, size_t k) {
    return k < note.headings.size() && note.headings[k];
}

// The widest tag of the note plus a gap; 0 for an untagged note.
inline float ReleaseTagColumn(const glass::Painter* painter, const ReleaseNoteView& note, float scale) {
    float widest = 0.0f;
    for (size_t k = 0; painter && k < note.lines.size(); ++k)
        if (ReleaseLineTagged(note, k))
            widest = (std::max)(widest, painter->MeasureBadgeWidth(note.tag_labels[k]));
    return widest > 0.0f ? widest + kReleaseBadgeGapDip * scale : 0.0f;
}

struct ReleaseLineBox {
    float gap_above = 0.0f;  // headings after the first line
    float text_h = 0.0f;
    float legend_h = 0.0f;   // the count row under the summary line
    float Total() const { return gap_above + text_h + legend_h; }
};

inline ReleaseLineBox MeasureReleaseLine(const glass::Painter* painter, const ReleaseNoteView& note,
                                         size_t k, float text_w, float tag_col,
                                         const ReleaseTagSummary& summary, float scale) {
    ReleaseLineBox box;
    const std::wstring& line = note.lines[k];
    if (ReleaseLineHeading(note, k)) {
        if (k > 0) box.gap_above = kReleaseHeadingGapDip * scale;
        const float h = painter ? painter->MeasureWrappedSectionHeight(line, text_w) : 0.0f;
        box.text_h = h > 0.0f ? h : 20.0f * scale;
    } else if (tag_col > 0.0f && ReleaseLineTagged(note, k)) {
        const float width = (std::max)(40.0f * scale, text_w - tag_col);
        box.text_h = (std::max)(kReleaseBadgeHeightDip * scale, ReleaseLineHeight(painter, line, width, scale));
    } else {
        box.text_h = ReleaseLineHeight(painter, line, text_w, scale);
    }
    const bool plain_first = k == 0 && !(k < note.bullets.size() && note.bullets[k]) && !ReleaseLineHeading(note, k);
    if (plain_first && summary.any) box.legend_h = kReleaseLegendHeightDip * scale;
    return box;
}

// 新功能 accent, 新设置 purple, 改进 green, 修复 amber; high contrast keeps system colours.
inline void StyleReleaseBadge(glass::BadgeSpec& spec, ReleaseTag tag, bool dark) {
    spec.use_custom_colors = false;
    switch (tag) {
    case ReleaseTag::New: spec.kind = glass::BadgeKind::Accent; break;
    case ReleaseTag::Improved: spec.kind = glass::BadgeKind::Success; break;
    case ReleaseTag::Fixed: spec.kind = glass::BadgeKind::Warning; break;
    case ReleaseTag::Setting:
        spec.kind = glass::BadgeKind::Neutral;
        spec.use_custom_colors = true;
        spec.custom_background = dark ? D2D1::ColorF(0x352A55) : D2D1::ColorF(0xEEE6FF);
        spec.custom_foreground = dark ? D2D1::ColorF(0xC9AEFF) : D2D1::ColorF(0x6B2FD6);
        break;
    default: spec.kind = glass::BadgeKind::Neutral; break;
    }
}

#include "settings_layout_sections.h"
#include "settings_sysctx_layout.h"
#include "settings_shortcuts_layout.h"
#include "settings_ai_layout.h"
#include "settings_assistant_layout.h"


bool ContainsPt(const D2D1_RECT_F& rc, float x, float y) {
    return x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom;
}

HitTestResult::Region StatusBarHitRegion(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                         float x, float y, float scale, float status_height,
                                         Compositor* compositor, int* index = nullptr) {
    IDWriteFactory2* factory = compositor ? compositor->DwriteFactory() : nullptr;
    IDWriteTextFormat* fmt = compositor ? compositor->SmallFormat() : nullptr;
    const StatusBarMetrics sb = MakeStatusBarMetrics(
        vm, rect, scale, status_height, factory, fmt);
    if (ContainsPt(sb.undo_button, x, y)) return HitTestResult::StatusUndo;
    if (vm.status.can_redo && ContainsPt(sb.redo_button, x, y)) return HitTestResult::StatusRedo;
    if (ContainsPt(sb.undo_chip, x, y)) return HitTestResult::StatusUndoHistory;
    if (sb.ai_chip.right > sb.ai_chip.left && ContainsPt(sb.ai_chip, x, y)) return HitTestResult::StatusBarAi;
    if (sb.git_chip.right > sb.git_chip.left && ContainsPt(sb.git_chip, x, y)) return HitTestResult::StatusBarGit;
    for (size_t i = 0; i < sb.extension_chips.size(); ++i) {
        const auto& chip = sb.extension_chips[i];
        if (chip.right > chip.left && ContainsPt(chip, x, y)) {
            if (index) *index = static_cast<int>(i);
            return HitTestResult::StatusBarExtension;
        }
    }
    if (vm.status.query_cancellable && ContainsPt(sb.cancel_search, x, y)) return HitTestResult::StatusBarCancelSearch;
    if (sb.hint_action.right > sb.hint_action.left && ContainsPt(sb.hint_action, x, y))
        return HitTestResult::StatusHintAction;
    return !vm.status.query_active && !vm.status.task_is_update && ContainsPt(sb.task, x, y) ? HitTestResult::StatusBarTask
                                    : HitTestResult::StatusBar;
}

// Tag view condition bar (pulse_tag_redesign §5). Row 1: the terms, the 位置
// chip, ＋ 条件 and 保存视图 (kept at the end of the row; terms that do not fit before them
// get an empty rect); neighboring 任一 chips have 或 between them. Row 2:
// 细分, then the refinement chips that fit.
struct TagQueryBarLayout {
    std::vector<D2D1_RECT_F> chips;     // per tag_query_chips
    std::vector<D2D1_RECT_F> removes;   // the × of term and 位置 chips (empty for ＋ / 保存)
    std::vector<D2D1_RECT_F> or_marks;  // 或
    std::vector<D2D1_RECT_F> refine;    // per tag_query_refine
    D2D1_RECT_F refine_label{};
};

TagQueryBarLayout LayoutTagQueryBar(Compositor* compositor, const PaneViewModel& pane,
                                    const D2D1_RECT_F& bounds, float top, float scale) {
    using Chip = TagQueryChipView;
    TagQueryBarLayout out;
    IDWriteFactory2* factory = compositor ? compositor->DwriteFactory() : nullptr;
    IDWriteTextFormat* fmt = compositor ? compositor->SmallFormat() : nullptr;
    const auto text_w = [&](const std::wstring& text) {
        const float w = factory && fmt ? MeasureTextWidth(factory, fmt, text)
                                       : 7.0f * scale * static_cast<float>(text.size());
        return (std::min)(w, 160.0f * scale);
    };
    const auto count_w = [&](int count) {
        return count < 0 ? 0.0f : text_w(std::to_wstring(count)) + 6.0f * scale;
    };
    const float gap = 6.0f * scale;
    const float right = bounds.right - 10.0f * scale;
    const float chip_h = 28.0f * scale;
    const float y = top + (kTagQueryRowDip * scale - chip_h) * 0.5f;
    const auto chip_w = [&](const Chip& chip) {
        switch (chip.kind) {
        case Chip::Add:
        case Chip::Save: return (10.0f + 12.0f + 6.0f + 10.0f) * scale + text_w(chip.label);
        case Chip::Location: return (10.0f + 14.0f + 6.0f + 4.0f + 16.0f + 6.0f) * scale + text_w(chip.label);
        default: return (10.0f + 8.0f + 6.0f + 4.0f + 16.0f + 6.0f) * scale + text_w(chip.label);
        }
    };
    const size_t n = pane.tag_query_chips.size();
    out.chips.assign(n, D2D1_RECT_F{});
    out.removes.assign(n, D2D1_RECT_F{});
    // ＋ 条件 and 保存视图 end the row; their room is kept first.
    float limit = right;
    for (const Chip& chip : pane.tag_query_chips)
        if (chip.kind >= Chip::Add) limit -= chip_w(chip) + gap;
    const float or_w = text_w(pulse::l10n::Get(pulse::l10n::StringId::TagOr)) + 8.0f * scale;
    float x = bounds.left + 10.0f * scale;
    bool full = false;
    for (size_t i = 0; i < n; ++i) {
        const Chip& chip = pane.tag_query_chips[i];
        const bool add = chip.kind >= Chip::Add;
        const bool after_or = !add && i > 0 && chip.kind == Chip::Any &&
                              pane.tag_query_chips[i - 1].kind == Chip::Any;
        const float left = after_or ? x + or_w - gap * 0.5f : x;
        const float w = chip_w(chip);
        if (!add && (full || left + w > limit)) {
            full = true;
            continue;
        }
        if (after_or) out.or_marks.push_back(D2D1::RectF(x - gap * 0.5f, y, left, y + chip_h));
        out.chips[i] = D2D1::RectF(left, y, left + w, y + chip_h);
        if (!add) {
            const float cy = y + chip_h * 0.5f;
            out.removes[i] = D2D1::RectF(left + w - 24.0f * scale, cy - 10.0f * scale,
                                         left + w - 4.0f * scale, cy + 10.0f * scale);
        }
        x = left + w + gap;
    }

    const size_t m = pane.tag_query_refine.size();
    out.refine.assign(m, D2D1_RECT_F{});
    if (m == 0) return out;
    const float refine_h = 24.0f * scale;
    const float ry = top + kTagQueryRowDip * scale + (kTagQueryRefineDip * scale - refine_h) * 0.5f - 4.0f * scale;
    const std::wstring& label = pulse::l10n::Get(pulse::l10n::StringId::TagRefineLabel);
    float rx = bounds.left + 12.0f * scale;
    out.refine_label = D2D1::RectF(rx, ry, rx + text_w(label) + 2.0f * scale, ry + refine_h);
    rx = out.refine_label.right + 8.0f * scale;
    for (size_t i = 0; i < m; ++i) {
        const Chip& chip = pane.tag_query_refine[i];
        const float lead = chip.kind == Chip::RefineLocation ? 14.0f : 8.0f;
        const float w = (8.0f + lead + 6.0f + 8.0f) * scale + text_w(chip.label) + count_w(chip.count);
        if (rx + w > right) break;
        out.refine[i] = D2D1::RectF(rx, ry, rx + w, ry + refine_h);
        rx += w + 4.0f * scale;
    }
    return out;
}

bool IsHovered(const WindowViewModel& vm, HitTestResult::Region region, int index = -1,
               int sub_index = -1) {
    return vm.hover_region == static_cast<int>(region) &&
        (index < 0 || vm.hover_control_index == index) &&
        (sub_index < 0 || vm.hover_sub_index == sub_index);
}

bool TabCloseVisible(const WindowViewModel& vm, int index, float tab_w, float scale) {
    if (index >= 0 && index < static_cast<int>(vm.tabs.size()) &&
        vm.tabs[static_cast<size_t>(index)].pinned)
        return false; // Chrome: pinned tabs have no close affordance
    if (tab_w >= kTabCloseAlwaysW * scale) return true;
    if (index >= 0 && index < static_cast<int>(vm.tabs.size()) && vm.tabs[static_cast<size_t>(index)].active)
        return true;
    return IsHovered(vm, HitTestResult::Tab, index) ||
           IsHovered(vm, HitTestResult::TabClose, index);
}

std::wstring FitFileName(Compositor* compositor, IDWriteFactory2* factory,
                                IDWriteTextFormat* fmt, const std::wstring& name, float max_w) {
    if (name.empty() || max_w <= 1.0f) return {};
    const auto measure = [&](const std::wstring& s) {
        return MeasureLayoutText(compositor, factory, fmt, s);
    };
    if (measure(name) <= max_w) return name;

    size_t dot = name.find_last_of(L'.');
    std::wstring ext;
    std::wstring stem = name;
    if (dot != std::wstring::npos && dot > 0 && dot + 1 < name.size()) {
        const size_t ext_len = name.size() - dot;
        if (ext_len >= 2 && ext_len <= 9) {
            bool ok = true;
            for (size_t i = dot + 1; i < name.size(); ++i) {
                if (!std::iswalnum(name[i])) { ok = false; break; }
            }
            if (ok) {
                ext = name.substr(dot);
                stem = name.substr(0, dot);
            }
        }
    }

    const std::wstring tail = std::wstring(1, L'\u2026') + ext;
    const float tail_w = measure(tail);
    if (tail_w >= max_w) {
        const std::wstring ellip(1, L'\u2026');
        size_t lo = 0, hi = name.size();
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            if (measure(name.substr(0, mid) + ellip) <= max_w) lo = mid;
            else hi = mid - 1;
        }
        return lo == 0 ? ellip : name.substr(0, lo) + ellip;
    }

    size_t lo = 0, hi = stem.size();
    while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        if (measure(stem.substr(0, mid) + tail) <= max_w) lo = mid;
        else hi = mid - 1;
    }
    return stem.substr(0, lo) + tail;
}

float OverlapTagsWidth(int n, float diameter) {
    if (n <= 0) return 0.0f;
    return diameter + static_cast<float>(n - 1) * diameter * 0.52f;
}

float SpreadTagsWidth(int n, float diameter, float gap) {
    if (n <= 0) return 0.0f;
    return static_cast<float>(n) * diameter + static_cast<float>(n - 1) * gap;
}

float TagStepForLeftover(int n, float diameter, float spread_gap, float leftover) {
    if (n <= 1) return 0.0f;
    if (SpreadTagsWidth(n, diameter, spread_gap) <= leftover + 0.5f)
        return diameter + spread_gap;
    return diameter * 0.52f;
}

constexpr float kDetailsSnippetMinRowDip = 36.0f;

bool DetailsShowsSnippet(const PaneViewModel& vm) {
    if(vm.content_results && vm.view_mode == ViewMode::Details) return true;
    if (vm.view_mode != ViewMode::Details || !vm.search_snippets) return false;
    for (const auto& snippet : *vm.search_snippets) {
        if (!snippet.empty()) return true;
    }
    return false;
}

struct DetailsNameLine {
    float y = 0.0f;
    float h = 0.0f;
    float snippet_y = 0.0f;
    float snippet_h = 0.0f;
};

DetailsNameLine MakeDetailsNameLine(const D2D1_RECT_F& name_rc, const D2D1_RECT_F& cell,
                                    float scale, bool snippet) {
    DetailsNameLine line;
    line.y = name_rc.top;
    line.h = std::max(1.0f, name_rc.bottom - name_rc.top);
    if (!snippet) return line;
    const float row = std::max(1.0f, cell.bottom - cell.top);
    const float name_h = 16.0f * scale;
    const float snip_h = 14.0f * scale;
    const float top_pad = 1.0f * scale;
    const float bot_pad = 1.0f * scale;
    line.y = cell.top + top_pad;
    if (name_h + snip_h + top_pad + bot_pad <= row + 0.5f) {
        line.h = name_h;
        line.snippet_y = line.y + line.h;
        line.snippet_h = snip_h;
    } else {
        line.h = std::max(12.0f * scale, (row - top_pad - bot_pad) * (16.0f / 30.0f));
        line.snippet_y = line.y + line.h;
        line.snippet_h = std::max(10.0f * scale, cell.bottom - bot_pad - line.snippet_y);
    }
    return line;
}

// Name column: filename compresses first. Tags sit after the name — spread
// when leftover room fits every dot, otherwise overlap. Star / new tab / more
// dock to the column's right edge so trailing chrome stays a fixed width.
struct NameTrail {
    float name_x = 0.0f;
    float name_w = 0.0f;
    float line_w = 0.0f;
    int tag_n = 0;
    float tag_r = 0.0f;
    float tag_step = 0.0f;
    float tag_x0 = 0.0f;
    float tag_cy = 0.0f;
    D2D1_RECT_F badge{};
    D2D1_RECT_F star{};
    D2D1_RECT_F new_tab{};
    D2D1_RECT_F more{};
    bool show_star = false;
    bool show_new_tab = false;
    bool show_more = false;
};

float HighlightPaddingWidth(const std::wstring& name, const std::wstring& shown,
                            const std::vector<NameMatchRange>& matches, float scale) {
    return static_cast<float>(VisibleNameMatchRanges(name, shown, matches).size()) *
        2.0f * kNameHighlightPaddingDip * scale;
}

std::wstring FitHighlightedFileName(Compositor* compositor, IDWriteFactory2* factory,
                                   IDWriteTextFormat* fmt, const std::wstring& name, float budget,
                                   const std::vector<NameMatchRange>& matches, float scale) {
    float reserved = 0;
    for (;;) {
        const auto shown = FitFileName(compositor, factory, fmt, name, std::max(0.0f, budget - reserved));
        const float required = HighlightPaddingWidth(name, shown, matches, scale);
        if (required <= reserved) return shown;
        // Reserve only visible matches. A newly split match across ellipsis may
        // require one more iteration; the reservation grows monotonically.
        reserved = required;
    }
}

NameTrail LayoutNameTrail(float name_x, float text_y, float text_h,
                                 float col_right, float cell_top, float cell_bottom,
                                 float scale, const std::wstring& name, int tag_n,
                                 float badge_w,
                                 bool show_star, bool show_new_tab, bool show_more,
                                 Compositor* compositor, IDWriteFactory2* factory,
                                 IDWriteTextFormat* fmt, bool change_badge = false, int action_slots = 0,
                                 const std::vector<NameMatchRange>& matches = {},
                                 unsigned allowed_actions = 7u) {
    // allowed_actions: hover buttons the user keeps (bit 0 star, bit 1 new
    // tab, bit 2 more). A turned-off button is neither drawn nor reserved.
    show_star = show_star && (allowed_actions & 1u);
    show_new_tab = show_new_tab && (allowed_actions & 2u);
    show_more = show_more && (allowed_actions & 4u);
    NameTrail t;
    t.name_x = name_x;
    t.show_star = show_star;
    t.show_new_tab = show_new_tab;
    t.show_more = show_more;
    t.tag_n = std::clamp(tag_n, 0, 3);
    t.tag_r = 4.0f * scale;
    t.tag_cy = text_y + text_h * 0.5f;

    const float gap = 4.0f * scale;
    const float btn = 20.0f * scale;
    const float pad = 4.0f * scale;
    const float by = cell_top + (cell_bottom - cell_top - btn) * 0.5f;
    const float diameter = t.tag_r * 2.0f;

    // Star / new tab / more dock to the right edge of the name column so
    // every row lines up, independent of filename length.
    float dock = col_right - pad;
    bool reserve_actions = action_slots > 0 || (change_badge && badge_w > 0.0f);
    // Choose the action density from content, never hover state. Keep star and
    // more available; opening in a new tab is also in the more menu.
    const float full_name_width = MeasureLayoutText(compositor, factory, fmt, name) +
        HighlightPaddingWidth(name, name, matches, scale);
    const float content_width = full_name_width +
        badge_w + gap + (t.tag_n ? gap + OverlapTagsWidth(t.tag_n, diameter) : 0.0f);
    const bool compact_actions = action_slots == 2 || (reserve_actions &&
        content_width + 3 * (btn + gap) > dock - name_x);
    if (compact_actions) show_new_tab = false;
    const float readable_name = std::min(full_name_width, 96.0f * scale);
    const float minimum_tags = t.tag_n ? gap + OverlapTagsWidth(t.tag_n, diameter) : 0.0f;
    if (dock - name_x < readable_name + minimum_tags + 2 * (btn + gap)) {
        reserve_actions = false;
        show_star = show_new_tab = show_more = false;
    }
    t.show_star = show_star;
    t.show_more = show_more;
    t.show_new_tab = show_new_tab;
    // Left-to-right order from bits 3-8 (0 star, 1 new tab, 2 more); the
    // rightmost button docks first. Default: new tab, star, more.
    int order[3] = { 1, 0, 2 };
    if (const unsigned code = (allowed_actions >> 3) & 0x3Fu; code != 0)
        for (int i = 0; i < 3; ++i) order[i] = static_cast<int>((code >> (2 * i)) & 3u);
    for (int i = 2; i >= 0; --i) {
        if (order[i] == 2 && (allowed_actions & 4u) && (show_more || reserve_actions)) {
            t.more = D2D1::RectF(dock - btn, by, dock, by + btn);
            dock = t.more.left - gap;
        } else if (order[i] == 0 && (allowed_actions & 1u) && (show_star || reserve_actions)) {
            t.star = D2D1::RectF(dock - btn, by, dock, by + btn);
            dock = t.star.left - gap;
        } else if (order[i] == 1 && (allowed_actions & 2u) &&
                   (show_new_tab || (reserve_actions && !compact_actions))) {
            t.new_tab = D2D1::RectF(dock - btn, by, dock, by + btn);
            dock = t.new_tab.left - gap;
        }
    }
    t.line_w = std::max(0.0f, dock - name_x);

    while (t.tag_n > 0 && t.line_w < std::min(full_name_width, 24.0f * scale) +
        gap + OverlapTagsWidth(t.tag_n, diameter)) --t.tag_n;

    // Reserve the compact (overlapped) cluster so a long name still
    // compresses first. Spread only if leftover after the fitted name fits.
    badge_w = std::max(0.0f, badge_w);
    if (change_badge && dock - name_x < badge_w + 48.0f * scale +
        (t.tag_n ? gap + OverlapTagsWidth(t.tag_n, diameter) : 0.0f)) badge_w = 0.0f;
    const float badge_gap = badge_w > 0.0f ? gap : 0.0f;
    const float tags_w = OverlapTagsWidth(t.tag_n, diameter);
    const float tags_gap = t.tag_n > 0 ? gap : 0.0f;
    const float budget = std::max(0.0f,
        dock - name_x - badge_gap - badge_w - tags_gap - tags_w);
    const std::wstring fitted = FitHighlightedFileName(compositor, factory, fmt, name, budget, matches, scale);
    t.name_w = std::min(budget, MeasureLayoutText(compositor, factory, fmt, fitted) +
        HighlightPaddingWidth(name, fitted, matches, scale));
    float trail_x = name_x + t.name_w;
    if (badge_w > 0.0f && !change_badge) {
        trail_x += badge_gap;
        const float badge_h = std::min(20.0f * scale, text_h);
        const float badge_y = text_y + (text_h - badge_h) * 0.5f;
        t.badge = D2D1::RectF(trail_x, badge_y, trail_x + badge_w, badge_y + badge_h);
        trail_x += badge_w;
    }
    if (t.tag_n > 0) {
        t.tag_x0 = trail_x + gap;
        const float leftover = std::max(0.0f, dock - t.tag_x0 - (change_badge ? badge_w + badge_gap : 0.0f));
        t.tag_step = TagStepForLeftover(t.tag_n, diameter, gap, leftover);
    }
    if (change_badge && badge_w > 0.0f) {
        const float bx = t.tag_n > 0 ? t.tag_x0 + diameter + (t.tag_n - 1) * t.tag_step + gap : trail_x + gap;
        t.badge = D2D1::RectF(bx, text_y, std::min(dock, bx + badge_w), text_y + text_h);
    }
    if (!show_star) t.star = {};
    if (!show_new_tab) t.new_tab = {};
    if (!show_more) t.more = {};
    return t;
}

bool HasChangeBadge(const ChangeBadge& badge) {
    return !badge.label.empty() && badge.count > 0 && badge.status < 2;
}

float ChangeBadgeWidth(const ChangeBadge& badge, float scale, Compositor* compositor) {
    if (!HasChangeBadge(badge)) return 0.0f;
    return MeasureLayoutText(compositor, compositor->DwriteFactory(),
        compositor->SmallFormat(), badge.label) + (badge.has_deleted ? 48.0f : 34.0f) * scale;
}
D2D1_RECT_F ChangeTitleRect(const D2D1_RECT_F& bounds, float text_right, float height,
                          const ChangeBadge& badge, float scale, Compositor* compositor, const std::wstring& title,
                          float title_inset = 0.0f) {
    const float width = ChangeBadgeWidth(badge, scale, compositor);
    if (width <= 0 || text_right - bounds.left < width + 64.0f * scale) return {};
    const float title_width = MeasureLayoutText(compositor, compositor->DwriteFactory(), compositor->HeaderFormat(), title);
    const float left = std::min(text_right - width, bounds.left + 14.0f * scale + title_inset + title_width);
    return D2D1::RectF(left, bounds.top, left + width, bounds.top + height);
}
void DrawChangeBadge(Compositor* compositor, glass::Painter&, const ChangeBadge& badge,
                     D2D1_RECT_F rc, const Theme& theme, float scale) {
    if (!HasChangeBadge(badge) || rc.right <= rc.left) return;
    auto* dc = compositor->Dc();
    ComPtr<ID2D1SolidColorBrush> brush;
    const bool dark = 0.2126f * theme.bg.r + 0.7152f * theme.bg.g + 0.0722f * theme.bg.b < 0.5f;
    const auto recent_color = HexColor(dark ? 0x65D9E8 : 0x087F99);
    const auto older_color = HexColor(dark ? 0x85ADB4 : 0x4A7580);
    const auto color = badge.status == 2 ? theme.text_secondary :
        badge.status == 1 ? older_color : recent_color;
    if (FAILED(dc->CreateSolidColorBrush(theme.stroke_card, &brush))) return;
    const float cy = (rc.top + rc.bottom) * 0.5f;
    dc->DrawLine({rc.left + 2 * scale, cy - 6 * scale}, {rc.left + 2 * scale, cy + 6 * scale}, brush.get(), scale);
    brush->SetColor(color);
    const float cx = rc.left + 14 * scale;
    dc->DrawEllipse(D2D1::Ellipse({cx, cy}, 4.5f * scale, 4.5f * scale), brush.get(), scale);
    dc->DrawLine({cx, cy - 3 * scale}, {cx, cy}, brush.get(), scale);
    dc->DrawLine({cx, cy}, {cx + 2 * scale, cy + scale}, brush.get(), scale);
    auto text = rc; text.left += 23 * scale;
    if (badge.has_deleted) text.right -= 14 * scale;
    brush->SetColor(color);
    // 变更徽标在 Auto 下使用合成器，其余模式保留原路径。
    if (typography::UseLumaTextForUi())
        DrawTextEndEllipsis(compositor, compositor->SmallFormat(), brush.get(),
            badge.label, text.left, text.top, std::max(0.0f, text.right - text.left), text.bottom - text.top);
    else
    DrawTextEndEllipsis(dc, compositor->DwriteFactory(), compositor->SmallFormat(), brush.get(),
        badge.label, text.left, text.top, std::max(0.0f, text.right - text.left), text.bottom - text.top);
    if (badge.has_deleted) {
        brush->SetColor(badge.status == 2 ? theme.text_secondary : D2D1::ColorF(0xC58A38));
        dc->DrawLine({rc.right - 10 * scale, cy}, {rc.right - 4 * scale, cy}, brush.get(), 2 * scale);
    }
}
int ChangePopoverLineCount(const ChangePopover& popup) {
    return std::clamp(1 + static_cast<int>(std::count(popup.summary.begin(), popup.summary.end(), L'\n')), 1, 8);
}
D2D1_RECT_F ChangePopoverRect(const ChangePopover& popup, const D2D1_RECT_F& bounds, float scale) {
    const float w = std::min(320.0f * scale, bounds.right - bounds.left - 16 * scale);
    const float h = (54.0f + 24.0f * ChangePopoverLineCount(popup)) * scale;
    const float x = std::clamp(popup.x, bounds.left + 8 * scale, std::max(bounds.left + 8 * scale, bounds.right - w - 8 * scale));
    const float y = std::clamp(popup.y + 10 * scale, bounds.top + 8 * scale, std::max(bounds.top + 8 * scale, bounds.bottom - h - 8 * scale));
    return D2D1::RectF(x, y, x + w, y + h);
}
inline bool IsToolbarCommandRegion(int region) noexcept {
    using R = HitTestResult;
    switch (static_cast<R::Region>(region)) {
    case R::NewButton: case R::NewButtonArrow:
    case R::Cut: case R::Copy: case R::Paste: case R::Rename: case R::Delete:
    case R::SplitButton: case R::DetailsToggle: case R::PaneColumnLayout:
    case R::ToolbarSort: case R::ToolbarMore: case R::ToolbarSelAction:
    case R::ToolbarPin: case R::ToolbarPinLabel:
    case R::FilterBox: case R::FilterClear:
    case R::ToolbarGroup: case R::ToolbarGroupClear:
        return true;
    default:
        return false;
    }
}

inline std::wstring SplitPaneParentPrefix(const PaneViewModel& pane) {
    if (!pane.is_file_system || pane.path.empty()) return {};
    std::wstring p = pane.path;
    if (p.starts_with(L"\\\\?\\UNC\\")) p = L"\\\\" + p.substr(8);
    else if (p.starts_with(L"\\\\?\\")) p = p.substr(4);
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    if (p.size() <= 3) return {};
    if (p.starts_with(L"\\\\")) {
        const size_t first_sep = p.find_first_of(L"\\/", 2);
        if (first_sep == std::wstring::npos || first_sep + 1 >= p.size()) return {};
    }
    const size_t slash = p.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash == 0) return {};
    std::wstring parent = p.substr(0, slash);
    while (!parent.empty() && (parent.back() == L'\\' || parent.back() == L'/')) parent.pop_back();
    if (parent.empty()) return {};
    const size_t prev_slash = parent.find_last_of(L"\\/");
    std::wstring leaf = prev_slash == std::wstring::npos ? parent : parent.substr(prev_slash + 1);
    if (leaf.empty()) return {};
    return leaf + L" /";
}

struct SplitPaneHeaderLayout {
    D2D1_RECT_F icon{};
    std::wstring prefix;
    D2D1_RECT_F prefix_rect{};
    D2D1_RECT_F title_rect{};
    D2D1_RECT_F stamp_rect{};
    float title_end = 0.0f;
};

inline SplitPaneHeaderLayout LayoutSplitPaneHeader(const PaneViewModel& pane, const D2D1_RECT_F& bounds,
                                                   float text_right, float height, bool focused,
                                                   float scale, Compositor* compositor) {
    SplitPaneHeaderLayout out;
    const float icon_side = 16.0f * scale;
    const float icon_left = bounds.left + 12.0f * scale;
    const float icon_top = bounds.top + (height - icon_side) * 0.5f;
    out.icon = D2D1::RectF(icon_left, icon_top, icon_left + icon_side, icon_top + icon_side);
    float cursor = out.icon.right + 6.0f * scale;
    out.title_end = cursor;
    if (!compositor || !compositor->DwriteFactory()) {
        out.title_rect = D2D1::RectF(cursor, bounds.top, std::max(cursor, text_right), bounds.top + height);
        return out;
    }
    IDWriteFactory2* dwrite = compositor->DwriteFactory();
    IDWriteTextFormat* title_fmt = focused
        ? (compositor->TabActiveFormat() ? compositor->TabActiveFormat() : compositor->HeaderFormat())
        : (compositor->TabFormat() ? compositor->TabFormat() : compositor->TextFormat());
    IDWriteTextFormat* pre_fmt = compositor->FileNameFormat() ? compositor->FileNameFormat() : compositor->SmallFormat();
    IDWriteTextFormat* small_fmt = compositor->SmallFormat();

    float stamp_w = 0.0f;
    if (HasChangeBadge(pane.title_change_badge) && small_fmt) {
        const float label_w = MeasureLayoutText(compositor, dwrite, small_fmt, pane.title_change_badge.label);
        const float raw_w = (6.0f + 6.0f + 4.0f + 7.0f + (pane.title_change_badge.has_deleted ? 10.0f : 0.0f)) * scale + label_w;
        if (text_right - cursor >= raw_w + 56.0f * scale) stamp_w = raw_w;
    }
    const float stamp_reserve = stamp_w > 0.0f ? stamp_w + 6.0f * scale : 0.0f;

    std::wstring pre = SplitPaneParentPrefix(pane);
    if (!pre.empty() && pre_fmt) {
        const float pre_w = MeasureLayoutText(compositor, dwrite, pre_fmt, pre);
        if (text_right - cursor - stamp_reserve >= pre_w + 6.0f * scale + 56.0f * scale) {
            out.prefix = std::move(pre);
            out.prefix_rect = D2D1::RectF(cursor, bounds.top, cursor + pre_w + 2.0f * scale, bounds.top + height);
            cursor += pre_w + 6.0f * scale;
        }
    }

    const float max_title_w = std::max(0.0f, text_right - stamp_reserve - cursor);
    const float natural_title_w = title_fmt ? MeasureLayoutText(compositor, dwrite, title_fmt, pane.header_text) : 0.0f;
    const float shown_title_w = std::min(max_title_w, natural_title_w);
    out.title_rect = D2D1::RectF(cursor, bounds.top, cursor + max_title_w, bounds.top + height);
    out.title_end = cursor + shown_title_w;

    if (stamp_w > 0.0f) {
        const float stamp_h = 20.0f * scale;
        const float stamp_left = out.title_end + 6.0f * scale;
        const float stamp_top = bounds.top + (height - stamp_h) * 0.5f;
        out.stamp_rect = D2D1::RectF(stamp_left, stamp_top, std::min(text_right, stamp_left + stamp_w), stamp_top + stamp_h);
        out.title_end = out.stamp_rect.right;
    }
    return out;
}

inline void DrawSplitChangeStamp(Compositor* compositor, const ChangeBadge& badge, const D2D1_RECT_F& rc,
                                 float focus_t, const Theme& theme, const D2D1_COLOR_F& accent_ink, float scale) {
    if (!HasChangeBadge(badge) || rc.right <= rc.left || !compositor || !compositor->Dc()) return;
    auto* dc = compositor->Dc();
    ComPtr<ID2D1SolidColorBrush> brush;
    const float radius = (rc.bottom - rc.top) * 0.5f;
    const D2D1_COLOR_F inactive_bg = theme.fill_hover;
    const D2D1_COLOR_F active_bg = WithAlpha(accent_ink, 0.09f);
    const D2D1_COLOR_F bg{
        inactive_bg.r + (active_bg.r - inactive_bg.r) * focus_t,
        inactive_bg.g + (active_bg.g - inactive_bg.g) * focus_t,
        inactive_bg.b + (active_bg.b - inactive_bg.b) * focus_t,
        inactive_bg.a + (active_bg.a - inactive_bg.a) * focus_t,
    };
    if (FAILED(dc->CreateSolidColorBrush(bg, &brush))) return;
    dc->FillRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), brush.get());

    const D2D1_COLOR_F active_dot = badge.status == 0 ? HexColor(0x2FA36B)
                                  : badge.status == 1 ? HexColor(0x4A9080) : theme.text_disabled;
    const D2D1_COLOR_F inactive_dot = theme.text_disabled;
    const D2D1_COLOR_F dot_color = D2D1_COLOR_F{
        inactive_dot.r + (active_dot.r - inactive_dot.r) * focus_t,
        inactive_dot.g + (active_dot.g - inactive_dot.g) * focus_t,
        inactive_dot.b + (active_dot.b - inactive_dot.b) * focus_t,
        inactive_dot.a + (active_dot.a - inactive_dot.a) * focus_t,
    };
    const float cy = (rc.top + rc.bottom) * 0.5f;
    const float dot_r = 3.0f * scale;
    const float dot_cx = rc.left + 6.0f * scale + dot_r;
    brush->SetColor(dot_color);
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dot_cx, cy), dot_r, dot_r), brush.get());

    const D2D1_COLOR_F text_color{
        theme.text_disabled.r + (theme.text_secondary.r - theme.text_disabled.r) * focus_t,
        theme.text_disabled.g + (theme.text_secondary.g - theme.text_disabled.g) * focus_t,
        theme.text_disabled.b + (theme.text_secondary.b - theme.text_disabled.b) * focus_t,
        theme.text_disabled.a + (theme.text_secondary.a - theme.text_disabled.a) * focus_t,
    };
    float text_left = dot_cx + dot_r + 4.0f * scale;
    float text_right = rc.right - 7.0f * scale - (badge.has_deleted ? 10.0f * scale : 0.0f);
    brush->SetColor(text_color);
    DrawTextEndEllipsis(compositor, compositor->SmallFormat(), brush.get(),
                        badge.label, text_left, rc.top, std::max(0.0f, text_right - text_left), rc.bottom - rc.top);
    if (badge.has_deleted) {
        const D2D1_COLOR_F del_color = focus_t > 0.5f ? HexColor(0xC58A38) : theme.text_disabled;
        brush->SetColor(del_color);
        dc->DrawLine(D2D1::Point2F(rc.right - 12.0f * scale, cy),
                     D2D1::Point2F(rc.right - 6.0f * scale, cy), brush.get(), 1.8f * scale);
    }
}

struct ScrollbarMetrics {
    float thumbY, thumbH;
    bool valid;
};

ScrollbarMetrics ComputeScrollbar(float viewH, float totalH, float scrollY, float rowH) {
    ScrollbarMetrics m{};
    if (totalH <= viewH || viewH <= 0) return m;
    m.valid = true;
    m.thumbH = std::min(viewH, std::max(rowH, viewH * (viewH / totalH)));
    m.thumbY = std::clamp(scrollY / (totalH - viewH), 0.0f, 1.0f) * (viewH - m.thumbH);
    return m;
}
} // namespace

} // namespace pulse::ui
