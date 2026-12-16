// ui_settings_view.cpp — Settings page layout and painting.
#include "../common/windows_compat.h"
#include "glass_segments.h"
#include "ui_renderer.h"
#include "ui_renderer_internal.h"
#include "settings_page_ids.h"
#include "settings_glass_controls.h"
#include "window_glass_theme.h"
#include "store_icons.h"
#include "ui_layout_icons.h"
#include "../common/localization.h"
#include "tab_shape.h"
#include <unordered_map>
#include "bloom_accent_picker.h"
#include "typography.h"
#include "../app/resource.h"
#include "../app/places.h"
#include "../common/text_format.h"
#include <windowsx.h>
#include <d2d1effects.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <string_view>

namespace pulse::ui {

namespace {
// Bounds are shared with the backdrop and input; keep the mask through the scrollbar
// draw and the early return for search results. Flat settings need no extra layer.
class SettingsContentClip {
public:
    SettingsContentClip(ID2D1DeviceContext* dc, const SettingsLayout& layout) : dc_(dc) {
        if (layout.content_radius <= 0.0f) return;
        const auto mask = layout.ContentMask();
        ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        if (factory.get() && SUCCEEDED(factory->CreateRoundedRectangleGeometry(mask, &geometry_))) {
            dc->PushLayer(D2D1::LayerParameters1(mask.rect, geometry_.get()), nullptr);
        } else {
            // On allocation failure prefer losing a little padding to painting over the rim.
            auto safe = mask.rect;
            safe.left += mask.radiusX;
            safe.right -= mask.radiusX;
            dc->PushAxisAlignedClip(safe, D2D1_ANTIALIAS_MODE_ALIASED);
            fallback_ = true;
        }
    }
    ~SettingsContentClip() { Pop(); }
    void Pop() {
        if (geometry_.get()) {
            dc_->PopLayer();
            geometry_.reset();
        } else if (fallback_) {
            dc_->PopAxisAlignedClip();
            fallback_ = false;
        }
    }
    SettingsContentClip(const SettingsContentClip&) = delete;
    SettingsContentClip& operator=(const SettingsContentClip&) = delete;
private:
    ID2D1DeviceContext* dc_;
    ComPtr<ID2D1RoundedRectangleGeometry> geometry_;
    bool fallback_ = false;
};

// The shared scrollbar over the content's right edge (thin at rest, full
// width with its track under the pointer); drawing and dragging share it.
glass::ScrollbarSpec SettingsScrollbar(const SettingsLayout& lay, float scale, const WindowViewModel& vm) {
    glass::ScrollbarSpec bar;
    bar.viewport = D2D1::RectF(lay.content.right - 12.0f * scale, lay.content.top,
                               lay.content.right - 2.0f * scale, lay.content.bottom);
    bar.viewport_extent = lay.content.bottom - lay.content.top;
    bar.content_extent = lay.content_h;
    bar.expand_progress = vm.settings_scrollbar_expand;
    bar.opacity = vm.settings_scrollbar_opacity;
    return bar;
}
} // namespace

void MainRenderer::DrawSettings(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& base_theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    const SettingsLayout lay = MakeSettingsLayout(vm, rect, scale_, title_bar_height_,
                                                  status_height_, &painter_);
    const bool glass_mode = glass_backdrop_active_;
    // In Liquid Glass mode, the Settings left nav sits directly on the unified
    // ultra-clear L0 shell (using 12 vertical bands for split-backdrop legibility),
    // while the settings content pane uses preset-adaptive L2 crystal glass.
    const bool kit_content = glass_mode && glass_style_.Workspace();
    constexpr int kNavBands = 12;
    struct NavBand {
        Theme theme{};
        float veil = 0.0f;
        bool dark = false;
    };
    std::array<NavBand, kNavBands> nav_bands{};
    const bool nav_per_band = glass_mode && lay.nav.bottom > lay.nav.top + 8.0f;
    Theme nav_theme = base_theme;
    Theme content_theme = base_theme;
    std::optional<Theme> stable_embedded_theme;
    float nav_veil = 0.0f;
    float content_veil = 0.0f;
    if (glass_mode) {
        const auto nav_m = glass_luma_grid_.SampleZonePx(
            lay.nav, rect, vm.dark, GlassZoneId::SidebarCard);
        nav_theme = MakeGlassZoneTheme(base_theme, nav_m, true, GlassZoneRole::Chrome);
        nav_veil = nav_m.recommended_veil_alpha;
        if (nav_per_band) {
            const float bh = (lay.nav.bottom - lay.nav.top) / static_cast<float>(kNavBands);
            for (int b = 0; b < kNavBands; ++b) {
                const D2D1_RECT_F brc = D2D1::RectF(
                    lay.nav.left, lay.nav.top + static_cast<float>(b) * bh,
                    lay.nav.right, lay.nav.top + static_cast<float>(b + 1) * bh);
                const auto bm = glass_luma_grid_.SampleZonePx(
                    brc, rect, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 16 + b);
                auto& bd = nav_bands[static_cast<size_t>(b)];
                bd.theme = MakeGlassZoneTheme(base_theme, bm, true, GlassZoneRole::Chrome);
                bd.veil = bm.recommended_veil_alpha;
                bd.dark = bm.light_ink;
            }
        }
        if (kit_content) {
            // The sheet and its controls share the kit's light/dark surface.
            // Only exposed navigation ink follows the wallpaper behind it.
            content_theme = MakeTheme(vm.dark, base_theme.accent);
            stable_embedded_theme = content_theme;
            glass_style_.Draw(GlassPart::Flyout, lay.content, false, 0.74f);
        } else {
            const auto content_m = glass_luma_grid_.SampleZonePx(
                lay.content, rect, vm.dark, GlassZoneId::SettingsPage);
            content_theme = MakeGlassZoneTheme(base_theme, content_m, true, GlassZoneRole::SettingsPage);
            // Quantize continuous EMA luma/veil drift for embedded plugin child HWNDs so live video
            // wallpaper does not thrash SetEmbeddedSurface / SetThemeOverride at 60 Hz.
            stable_embedded_theme = MakeGlassZoneTheme(
                base_theme, StabilizeEmbeddedGlassMetrics(content_m), true, GlassZoneRole::SettingsPage);
            content_veil = content_m.recommended_veil_alpha;
        }
        ApplyZoneSurface(nav_theme, true, nav_veil);
    }
    // A plugin's page docked in the content pane uses the pane's glass theme, as this page's own
    // cards and controls do (ExtensionPanel::SetEmbeddedSurface).
    embedded_theme_ = stable_embedded_theme;
    struct SettingsZoneRestore {
        MainRenderer* self;
        const Theme* restore;
        bool active;
        ~SettingsZoneRestore() {
            if (active) self->ApplyZoneSurface(*restore, false, 0.0f);
        }
    } settings_zone_restore{this, &base_theme, glass_mode};

    bool nav_dark = ThemeIsDark(nav_theme);
    const bool dark_ui = ThemeIsDark(content_theme);
    if (glass_style_.Active() && !glass_mode) {
        glass_style_.Draw(GlassPart::Sidebar, lay.nav);
        // LiquidGlassUI: the page has no slab of its own. Its cards are glass straight over the window backdrop, like the gallery.
    } else if (!glass_mode) {
        D2D1_COLOR_F nav_bg = nav_theme.tab_bg;
        if (vm.backdrop_enabled) {
            // Follows 侧边栏与标题栏: as before at 10, solid at 0, gone at 100.
            nav_bg.a = nav_dark ? 0.62f : 0.70f;
            const int v = std::clamp(vm.frame_transparency, 0, 100);
            nav_bg.a = v <= 10 ? nav_bg.a + (1.0f - nav_bg.a) * static_cast<float>(10 - v) / 10.0f
                               : nav_bg.a * static_cast<float>(100 - v) / 90.0f;
        }
        MakeBrush(dc, nav_bg, brFillHover_);
        FillRect(dc, brFillHover_.get(), lay.nav.left, lay.nav.top,
                 lay.nav.right - lay.nav.left, lay.nav.bottom - lay.nav.top);
        FillRect(dc, brStrokeDivider_.get(), lay.nav.right - 1.0f, lay.nav.top, 1.0f,
                 lay.nav.bottom - lay.nav.top);
    }
    Theme theme = nav_theme;
    int active_nav_band = -1;
    auto apply_nav_band = [&](const D2D1_RECT_F& item_rc) {
        if (!nav_per_band) return;
        const float cy = (item_rc.top + item_rc.bottom) * 0.5f;
        const float t = std::clamp((cy - lay.nav.top) / (std::max)(1.0f, lay.nav.bottom - lay.nav.top), 0.0f, 0.9999f);
        const int b = std::clamp(static_cast<int>(t * static_cast<float>(kNavBands)), 0, kNavBands - 1);
        if (b == active_nav_band) return;
        active_nav_band = b;
        const auto& bd = nav_bands[static_cast<size_t>(b)];
        theme = bd.theme;
        nav_dark = bd.dark;
        ApplyZoneSurface(theme, true, bd.veil);
    };

    const bool compact_nav = lay.nav.right - lay.nav.left < 100*scale_;
    const SettingsGlassControls controls{painter_, vm, settings_segment_motion_, motion_frame_, motion_now_, motion_frame_wanted_};
    // Before the first keystroke the compact editor floats over the current
    // page. Draw it last, outside the page clip, so titles cannot cover it.
    const bool floating_search = compact_nav && vm.settings_search_edit_visible && vm.settings_search_query.empty();
    const auto draw_search = [&] {
        apply_nav_band(lay.search_box);
        const auto search_hint = l10n::Get(l10n::StringId::SettingsFind);
        glass::TextFieldSpec search;
        search.bounds = lay.search_box;
        search.leading_glyph = kIconSearch;
        search.compact_leading_glyph = true;
        search.text = vm.settings_search_query;
        search.placeholder = search_hint;
        search.suppress_text = (compact_nav && vm.settings_search_query.empty()) || vm.settings_search_edit_visible;
        search.hosted_edit = vm.settings_search_edit_visible && !painter_.GlassMode();
        search.state.focused = vm.settings_search_edit_visible;
        search.state.hovered = IsHovered(vm, HitTestResult::SettingsFind);
        if (lay.search_clear.right > lay.search_clear.left) search.trailing_width = 30.0f;
        else if (!compact_nav && !vm.settings_search_edit_visible && lay.search_box.right - lay.search_box.left >= 170*scale_)
            search.trailing_keycap = L"Ctrl+F";
        const auto& field_theme = kit_content ? content_theme : theme;
        const float saved_veil = painter_.GlassVeilAlpha();
        if (kit_content) painter_.SetGlassRowTheme(field_theme, content_veil);
        if (floating_search)
            painter_.FillRoundedRect(search.bounds, 18*scale_, WithAlpha(field_theme.surface_sheet, 1.0f));
        painter_.DrawTextField(search);
        if (lay.search_clear.right > lay.search_clear.left) {
            DrawButton(lay.search_clear, field_theme,
                IsHovered(vm, HitTestResult::SettingsSearchClear) ? field_theme.fill_hover : kTransparent,
                L"\xE711", L"", field_theme.text_secondary, true, true, 0.65f);
        }
        if (kit_content) painter_.SetGlassRowTheme(theme, saved_veil);
    };
    if (!floating_search) draw_search();
    if (lay.nav_toggle.right > lay.nav_toggle.left) {
        // NavigationView hamburger: a frosted bead on hover, ink kept legible.
        apply_nav_band(lay.nav_toggle);
        const bool hot = IsHovered(vm, HitTestResult::SettingsNavToggle);
        const bool drawn = hot && glass_mode && glass_style_.Draw(GlassPart::Hover, lay.nav_toggle, vm.button_pressed);
        DrawButton(lay.nav_toggle, theme, hot && !drawn ? theme.fill_hover : kTransparent,
                   L"\xE700", L"", theme.text, true, true, 1.0f);
    }
    MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
    if (lay.nav_row[3].bottom > lay.nav_row[3].top) {  // dropped by a very low window
        apply_nav_band(lay.nav_row[3]);
        FillRect(dc, brStrokeDivider_.get(), lay.nav.left+16*scale_, lay.nav_row[3].top-12*scale_,
            lay.nav.right-lay.nav.left-32*scale_, 1);
    }
    // A low window lists 关于 with the other rows; the version line gives way.
    // A very low window drops the about row (empty rect); the version line goes with it.
    if (!compact_nav && lay.nav_row[3].bottom > lay.nav_row[3].top && lay.nav_row[3].bottom + 4*scale_ <= lay.nav.bottom-40*scale_) {
        const D2D1_RECT_F ver_rc = D2D1::RectF(lay.nav.left+20*scale_,lay.nav.bottom-40*scale_,lay.nav.right-12*scale_,lay.nav.bottom-16*scale_);
        apply_nav_band(ver_rc);
        painter_.DrawText(L"Pulse " + vm.settings_version, ver_rc,
            compositor_->SmallFormat(),theme.text_secondary);
    }

    static constexpr pulse::l10n::StringId kNav[] = {
        pulse::l10n::StringId::SettingsGeneral,
        pulse::l10n::StringId::SettingsSearchIndex,
        pulse::l10n::StringId::SettingsContextMenu,
        pulse::l10n::StringId::SettingsAboutDiagnostics,
        pulse::l10n::StringId::SettingsDuplicates,
        pulse::l10n::StringId::SettingsGeneral,  // 5-8: see nav_label
        pulse::l10n::StringId::SettingsGeneral,
        pulse::l10n::StringId::SettingsGeneral,
        pulse::l10n::StringId::SettingsGeneral,
        pulse::l10n::StringId::SettingsFileList,
        pulse::l10n::StringId::SettingsPageTabs,
        pulse::l10n::StringId::SettingsPageSystem,
        pulse::l10n::StringId::SettingsPageFileOps,
        pulse::l10n::StringId::SettingsGeneral,  // 13: AI 与 MCP, no row (title: ai_text)
        pulse::l10n::StringId::AsstPageTitle,
        pulse::l10n::StringId::NativeExtensionSettingsTitle,
        pulse::l10n::StringId::SettingsPageUiLayout,
    };
    static_assert(std::size(kNav) == kSettingsNavCount);
    static constexpr const wchar_t* kNavIcon[] = {
        // 右键菜单 (2): the list glyph of its Pulse 右键菜单 card, not the gear.
        // 重复文件 (4) compares copies; Copy stays with 文件操作 (12).
        L"\xE771", kIconSearch, L"\xE8FD", kIconInfo, L"\xF5B5", L"\xE890",  // Quick Look
        L"\xF5DA",  // 系统右键菜单 (SysMenu; E71D drew 右键菜单's list)
        L"\xE765",  // 快捷键 (keyboard)
        L"\xE7B8",  // 增强包 (package)
        L"\xF5D0",  // 文件列表 (FileList: a folder and its rows)
        L"\xF5C7",  // 标签页与窗口 (TabStrip; E737 is the tray)
        L"\xE7E8",  // 启动与集成
        L"\xE8DE",  // 文件操作
        L"\xF5DB",  // AI 与 MCP (Plug; the sparkle is AI 助手's)
        L"\xF5C2",  // AI 助手 (sparkle, as the status bar chip)
        L"\xE713",  // Plugin settings (sub-page)
        L"\xF5C5",  // 界面布局 (UiLayout, as the 界面 title button)
    };
    static_assert(std::size(kNavIcon) == kSettingsNavCount);
    // Page 5 (快速预览) has no string-table entry; see pack_text. Page 2 is
    // the single 右键菜单 entry; page 6 shares its row (layer cards on both pages).
    auto nav_label = [](int page) -> std::wstring {
        if (page == 2 || page == 6) return std::wstring(sysctx_text::PageTitle());
        if (page == 7) return std::wstring(shortcuts_text::Title());
        if (page == 8) return l10n::Get(l10n::StringId::StoreTitle);
        if (page == 0) return pulse::l10n::Get(pulse::l10n::StringId::SettingsAppearance);
        return page == 5 ? std::wstring(pack_text::Title()) : pulse::l10n::Get(kNav[page]);
    };
    {
        // Group headings when the sidebar is tall enough, thin separators otherwise.
        static constexpr pulse::l10n::StringId kGroups[] = {
            pulse::l10n::StringId::SettingsNavPersonal, pulse::l10n::StringId::SettingsNavBrowse,
            pulse::l10n::StringId::SettingsNavSystem, pulse::l10n::StringId::SettingsNavFeatures,
            pulse::l10n::StringId::SettingsNavTools,
        };
        static_assert(std::size(kGroups) == kSettingsNavGroups);
        for (int g = 0; g < kSettingsNavGroups; ++g) {
            const auto& head = lay.nav_group_label[g];
            if (head.bottom > head.top) {
                apply_nav_band(head);
                painter_.DrawText(pulse::l10n::Get(kGroups[g]), head, compositor_->SmallFormat(), theme.text_secondary);
            }
            const auto& sep = lay.nav_separator[g];
            // 画廊式导航：分组之间只留空白，玻璃模式不画分隔线。
            if (sep.right > sep.left && !glass_style_.Workspace()) {
                apply_nav_band(sep);
                FillRect(dc, brStrokeDivider_.get(), sep.left, sep.top, sep.right - sep.left, 1);
            }
        }
    }
    // Sub-pages keep their parent selected: 系统右键菜单 (6) under 右键菜单,
    // AI 与 MCP (kSettingsPageAi) under 增强包.
    const int nav_page = vm.settings_page == 6 ? 2 : (vm.settings_page == kSettingsPageAi || vm.settings_page == kSettingsPageNativeExtensions) ? 8 : vm.settings_page;
    // Hover plate and selection pill glide between rows (ui_motion.h); the
    // accent bar travels with the pill.
    {
        const uint64_t now = motion_now_;
        // A resized or redocked rail is a new motion surface. Glide between
        // rows, never from the previous rail's width or DPI into the page.
        const auto rail = GlassCacheHashRect(GlassCacheHashFloat(1, scale_), lay.nav);
        int hovered_row = -1;
        for (int i = 0; i < kSettingsNavCount; ++i) {
            const auto& r = lay.nav_row[i];
            if (i != nav_page && r.bottom > r.top && r.right > r.left && IsHovered(vm, HitTestResult::SettingsNav, i))
                hovered_row = i;
        }
        // Shot hook: PULSE_SHOT_NAV_HOVER=<row>:<x fraction> hovers a row with the pointer at that x.
        static const std::pair<int, float> shot_hover = [] {
            wchar_t v[32]{};
            if (GetEnvironmentVariableW(L"PULSE_SHOT_NAV_HOVER", v, ARRAYSIZE(v)) == 0) return std::pair<int, float>{-1, 0.0f};
            wchar_t* end = nullptr;
            const int row = static_cast<int>(wcstol(v, &end, 10));
            return std::pair<int, float>{row, end && *end == L':' ? static_cast<float>(_wtof(end + 1)) : 0.5f};
        }();
        if (hovered_row < 0 && shot_hover.first >= 0 && shot_hover.first < kSettingsNavCount && shot_hover.first != nav_page &&
            lay.nav_row[shot_hover.first].bottom > lay.nav_row[shot_hover.first].top) {
            hovered_row = shot_hover.first;
            const auto& r = lay.nav_row[hovered_row];
            settings_nav_pointer_ = D2D1::Point2F(r.left + (r.right - r.left) * shot_hover.second, (r.top + r.bottom) * 0.5f);
        }
        settings_nav_hover_rc_ = {};
        if (hovered_row >= 0) {
            const D2D1_RECT_F rc = settings_nav_hover_.Update(
                rail, hovered_row, lay.nav_row[hovered_row], motion_frame_, now, 120);
            apply_nav_band(rc);
            if (!glass_style_.Draw(GlassPart::Hover, rc, vm.button_pressed)) {
                MakeBrush(dc, theme.fill_hover, brFillSelected_);
                FillRoundedRect(dc, brFillSelected_.get(), rc.left, rc.top,
                                rc.right - rc.left, rc.bottom - rc.top, 6.0f * scale_);
            }
            settings_nav_hover_rc_ = D2D1::RectF(rc.left - 2.0f * scale_, rc.top - 2.0f * scale_,
                                                 rc.right + 2.0f * scale_, rc.bottom + 2.0f * scale_);
            // NavigationView hover: a faint frost that follows the pointer along the row.
            const auto pt = settings_nav_pointer_;
            if (glass_mode && pt.x >= rc.left && pt.x <= rc.right && pt.y >= rc.top - 6.0f * scale_ && pt.y <= rc.bottom + 6.0f * scale_) {
                const float h = rc.bottom - rc.top, rad = h * 0.5f;
                const D2D1_GRADIENT_STOP stops[] = {
                    {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, nav_dark ? 0.20f : 0.62f)},
                    {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)}};
                ID2D1GradientStopCollection* collection = nullptr;
                ID2D1RadialGradientBrush* frost = nullptr;
                if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &collection)) && collection &&
                    SUCCEEDED(dc->CreateRadialGradientBrush(
                        D2D1::RadialGradientBrushProperties(D2D1::Point2F(pt.x, (rc.top + rc.bottom) * 0.5f),
                                                            D2D1::Point2F(0.0f, 0.0f), h * 1.7f, h * 0.9f),
                        collection, &frost)) && frost)
                    dc->FillRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), frost);
                if (frost) frost->Release();
                if (collection) collection->Release();
            }
        }
        if (nav_page >= 0 && nav_page < kSettingsNavCount &&
            lay.nav_row[nav_page].bottom > lay.nav_row[nav_page].top) {
            const D2D1_RECT_F rc = settings_nav_pill_.Update(
                rail, nav_page, lay.nav_row[nav_page], motion_frame_, now, 200);
            apply_nav_band(rc);
            // LiquidGlassUI Tabs 的透镜：选中高亮静止时是平的；换页时它离开原位膨胀成清透玻璃滑过去，
            // 落位后变回平的高亮并闪一下光（张开程度按离目标行的距离算，静止时零成本）。
            struct NavLens { bool travelling = false; uint64_t landed = 0; };
            static std::unordered_map<const void*, NavLens> nav_lenses;
            NavLens& nav_lens = nav_lenses[this];
            const D2D1_RECT_F& goal = lay.nav_row[nav_page];
            const float row_h = (std::max)(1.0f, goal.bottom - goal.top);
            const float off = std::fabs((rc.top + rc.bottom) * 0.5f - (goal.top + goal.bottom) * 0.5f);
            const bool lens_ok = glass_mode && glass_style_.Workspace();
            // Shot hook: PULSE_SHOT_NAV_LENS=<pc> holds the lens open at that amount.
            static const float shot_lens = [] {
                wchar_t v[16]{};
                return GetEnvironmentVariableW(L"PULSE_SHOT_NAV_LENS", v, ARRAYSIZE(v)) ? static_cast<float>(_wtof(v)) : -1.0f;
            }();
            const float pc = !lens_ok ? 0.0f : shot_lens >= 0.0f ? (std::min)(shot_lens, 1.0f)
                                                                : std::clamp(off / (row_h * 0.6f), 0.0f, 1.0f);
            if (pc > 0.02f) nav_lens.travelling = true;
            else if (nav_lens.travelling) { nav_lens.travelling = false; nav_lens.landed = now ? now : 1; }
            float flash = 0.0f;
            if (nav_lens.landed && lens_ok) {
                const float t = static_cast<float>(now - nav_lens.landed) / 280.0f;
                if (t >= 1.0f) nav_lens.landed = 0;
                else { flash = 1.0f - t; RequestMotionFrame(); }
            }
            const bool lensed = pc > 0.02f &&
                glass_style_.Widget(GlassWidget::Track, rc, {}, {}, pc, 0, L"lens");
            if (lensed) {
            } else if (glass_style_.Draw(GlassPart::Selected, rc)) {
                if (flash > 0.0f) glass_style_.Widget(GlassWidget::Track, rc, {}, D2D1::ColorF(1.0f, 1.0f, 1.0f, flash), 0.0f, 0, L"lens");
            } else {
                MakeBrush(dc, theme.fill_selected, brFillSelected_);
                FillRoundedRect(dc, brFillSelected_.get(), rc.left, rc.top,
                                rc.right - rc.left, rc.bottom - rc.top, 6.0f * scale_);
                if (glass_mode) {
                    DrawGlassCapsuleSpecularRim(dc, rc, 6.0f * scale_, scale_, nav_dark, false);
                }
            }
            if (!glass_style_.Workspace()) {   // 玻璃模式：选中只是一枚玻璃胶囊，不再贴强调色竖条
                MakeBrush(dc, theme.accent, brFillSelected_);
                const float bar_h = (std::min)(20.0f * scale_, (rc.bottom - rc.top) * 0.45f);
                FillRoundedRect(dc, brFillSelected_.get(), rc.left, (rc.top + rc.bottom - bar_h) * 0.5f, 3*scale_, bar_h, 1.5f*scale_);
            } else {
                // NavigationView: a drop of accent liquid on the glass pill's
                // left edge. While the pill glides, the drop's head runs ahead
                // toward the new row and the tail stays behind (a short column).
                const D2D1_RECT_F& to = lay.nav_row[nav_page];
                const float cur = (rc.top + rc.bottom) * 0.5f, dst = (to.top + to.bottom) * 0.5f;
                const float lead = std::clamp(dst - cur, -36.0f * scale_, 36.0f * scale_);
                const float half = (std::min)(8.0f * scale_, (rc.bottom - rc.top) * 0.22f);
                const float top = (std::min)(cur, cur + lead) - half, bottom = (std::max)(cur, cur + lead) + half;
                const float bead_w = 4.0f * scale_, bead_x = rc.left + 5.0f * scale_;
                const D2D1_COLOR_F bead = theme.accent;
                // A bright rim keeps the accent drop distinct on a tinted pill.
                const D2D1_COLOR_F glow = nav_dark ? D2D1::ColorF(0xFFFFFF, 0.28f) : D2D1::ColorF(0xFFFFFF, 0.92f);
                MakeBrush(dc, glow, brFillSelected_);
                FillRoundedRect(dc, brFillSelected_.get(), bead_x - 1.5f * scale_, top - 1.5f * scale_,
                                bead_w + 3.0f * scale_, bottom - top + 3.0f * scale_, (bead_w + 3.0f * scale_) * 0.5f);
                MakeBrush(dc, bead, brFillSelected_);
                FillRoundedRect(dc, brFillSelected_.get(), bead_x, top, bead_w, bottom - top, bead_w * 0.5f);
            }
        }
    }
    for (int i = 0; i < kSettingsNavCount; ++i) {
        if (i == 6) continue;  // no row: reached through the 右键菜单 layer cards
        if (i == kSettingsPageAi) continue;  // no row: under 增强包
        if (i == kSettingsPageNativeExtensions) continue;  // no row: sub-page under 增强包
        const bool active = nav_page == i;
        const auto& rc = lay.nav_row[i];
        if (rc.bottom <= rc.top || rc.right <= rc.left) continue;
        apply_nav_band(rc);
        const bool matched = vm.settings_search_query.empty() || std::any_of(vm.settings_search_results.begin(), vm.settings_search_results.end(), [i](const auto& result) {
            const int mapped = result.page == 6 ? 2 : (result.page == kSettingsPageAi || result.page == kSettingsPageNativeExtensions) ? 8 : result.page;
            return mapped == i;
        });
        {
            // The mockup's nav icons (ui_modes_mockup.html settingsWindow navg).
            using CI = command_icons::Icon;
            UilGlyph g{};
            switch (i) {
            case 0: g = UilG(UilIcon::Palette); break;
            case kSettingsPageUiLayout: g = UilG(UilIcon::Layout); break;
            case 9: g = UilG(UilIcon::List2); break;
            case 10: g = UilG(UilIcon::Tabs); break;
            case 11: g = UilG(UilIcon::Power); break;
            case 12: g = UilG(CI::Copy); break;
            case 1: g = UilG(CI::Search); break;
            case 5: g = UilG(CI::Eye); break;
            case 8: g = UilG(CI::Zip); break;
            case kSettingsPageAssistant: g = UilG(CI::Sparkle); break;
            case 2: g = UilG(CI::List); break;
            case 7: g = UilG(UilIcon::Keyboard); break;
            case 3: g = UilG(CI::Info); break;
            default: break;
            }
            const auto active_accent = glass_mode ? GlassAccentInk(theme.accent, nav_dark) : theme.accent;
            const auto color = !matched ? theme.text_disabled : active ? active_accent : theme.text_secondary;
            if (g.s[0]) {
                const float cx = rc.left + (compact_nav ? 13.0f : 12.0f) * scale_ + 11.0f * scale_, cy = (rc.top + rc.bottom) * 0.5f;
                DrawUilIcon(g.s[1], D2D1::RectF(cx - 9.0f * scale_, cy - 9.0f * scale_, cx + 9.0f * scale_, cy + 9.0f * scale_), color, color);
            } else DrawIconText(rc.left + (compact_nav ? 13.0f : 12.0f) * scale_, rc.top, 22.0f * scale_, rc.bottom - rc.top,
                     kNavIcon[i], L"*", color, 0.85f);
        }
        MakeBrush(dc, matched ? theme.text : theme.text_disabled, brText_);
        if (!compact_nav) DrawTextRect(dc, compositor_->TextFormat(), brText_.get(), nav_label(i),
                     rc.left + 42.0f * scale_, rc.top, rc.right - rc.left - (vm.settings_search_query.empty() ? 48.0f : 72.0f) * scale_,
                     rc.bottom - rc.top);
        if (!vm.settings_search_query.empty()) {
            const auto count = std::count_if(vm.settings_search_results.begin(), vm.settings_search_results.end(), [i](const auto& result) {
                const int mapped = result.page == 6 ? 2 : (result.page == kSettingsPageAi || result.page == kSettingsPageNativeExtensions) ? 8 : result.page;
                return mapped == i;
            });
            if (compact_nav && count > 0) {
                painter_.FillRoundedRect({rc.right-8*scale_, rc.top+4*scale_, rc.right-3*scale_, rc.top+9*scale_},
                                         2.5f*scale_, theme.accent);
            } else if (count > 0) painter_.DrawText(std::to_wstring(count),
                D2D1::RectF(rc.right-26*scale_, rc.top, rc.right-4*scale_, rc.bottom), compositor_->SmallFormat(), theme.accent);
            continue;
        }
        // 快捷键: a red count of the keys that may not work (taken / IME);
        // 增强包: an accent count of the packs with a newer release.
        if ((i == 7 && vm.settings_shortcut_issues > 0) || (i == 8 && vm.settings_pack_updates > 0)) {
            const std::wstring count = std::to_wstring(i == 7 ? vm.settings_shortcut_issues : vm.settings_pack_updates);
            const float bw = (std::max)(18.0f * scale_, painter_.MeasureBadgeWidth(count) - 10.0f * scale_);
            const float mid = (rc.top + rc.bottom) * 0.5f;
            const bool dot = compact_nav && glass_style_.Workspace();
            // NavigationView, collapsed: the count becomes a ringed dot on the icon's corner.
            const float dot_x = rc.left + (13.0f + 11.0f + 7.0f) * scale_, dot_y = mid - 7.0f * scale_;
            const D2D1_RECT_F badge = dot
                ? D2D1::RectF(dot_x - 4.0f * scale_, dot_y - 4.0f * scale_, dot_x + 4.0f * scale_, dot_y + 4.0f * scale_)
                : compact_nav
                ? D2D1::RectF(rc.left + 26.0f * scale_, rc.top + 4.0f * scale_, rc.left + 26.0f * scale_ + bw, rc.top + 20.0f * scale_)
                : D2D1::RectF(rc.right - 10.0f * scale_ - bw, mid - 9.0f * scale_, rc.right - 10.0f * scale_, mid + 9.0f * scale_);
            const D2D1_COLOR_F badge_ink = i == 8 ? theme.accent : nav_dark ? D2D1::ColorF(0xE6716B) : D2D1::ColorF(0xC2413A);
            // LiquidGlassUI Badge：一滴着色玻璃，白字在玻璃里（收起时的小圆点仍是实色点）。
            if (!dot && glass_style_.Workspace() &&
                glass_style_.Widget(GlassWidget::Count, badge, {}, badge_ink, 0.0f, 0, count))
                continue;
            if (glass_style_.Workspace()) {
                // NavigationView badge: a bright ring lifts the count off the glass.
                const float ring = 1.5f * scale_;
                painter_.FillRoundedRect(D2D1::RectF(badge.left - ring, badge.top - ring, badge.right + ring, badge.bottom + ring),
                                         (badge.bottom - badge.top) * 0.5f + ring,
                                         nav_dark ? D2D1::ColorF(0x0B1220, 0.9f) : D2D1::ColorF(0xFFFFFF, 0.95f));
            }
            painter_.FillRoundedRect(badge, (badge.bottom - badge.top) * 0.5f, i == 8 ? theme.accent
                                     : nav_dark ? D2D1::ColorF(0xE6716B) : D2D1::ColorF(0xC2413A));
            if (!dot) painter_.DrawText(count, badge, compositor_->SmallFormat(), D2D1::ColorF(0xFFFFFF),
                                        glass::HorizontalAlignment::Center);
        }
        if (((i == kSettingsPageAssistant && vm.settings_assistant_new) || i == kSettingsPageUiLayout) && compact_nav && glass_style_.Workspace()) {
            // 新, collapsed: an accent dot with the same bright ring.
            const float mid = (rc.top + rc.bottom) * 0.5f;
            const float dot_x = rc.left + (13.0f + 11.0f + 7.0f) * scale_, dot_y = mid - 7.0f * scale_, ring = 1.5f * scale_;
            painter_.FillRoundedRect(D2D1::RectF(dot_x - 4.0f * scale_ - ring, dot_y - 4.0f * scale_ - ring,
                                                 dot_x + 4.0f * scale_ + ring, dot_y + 4.0f * scale_ + ring),
                                     4.0f * scale_ + ring, nav_dark ? D2D1::ColorF(0x0B1220, 0.9f) : D2D1::ColorF(0xFFFFFF, 0.95f));
            painter_.FillRoundedRect(D2D1::RectF(dot_x - 4.0f * scale_, dot_y - 4.0f * scale_, dot_x + 4.0f * scale_, dot_y + 4.0f * scale_),
                                     4.0f * scale_, theme.accent);
        }
        // AI 助手: 新 until it was opened in this run.
        if (((i == kSettingsPageAssistant && vm.settings_assistant_new) || i == kSettingsPageUiLayout) && !compact_nav) {
            const std::wstring& label = pulse::l10n::Get(pulse::l10n::StringId::SettingsNavNew);
            const float bw = painter_.MeasureBadgeWidth(label);
            const float mid = (rc.top + rc.bottom) * 0.5f;
            glass::BadgeSpec spec;
            spec.bounds = D2D1::RectF(rc.right - 10.0f * scale_ - bw, mid - 10.0f * scale_, rc.right - 10.0f * scale_,
                                      mid + 10.0f * scale_);
            spec.text = label;
            spec.kind = glass::BadgeKind::Accent;
            if (!(glass_style_.Workspace() &&
                  glass_style_.Widget(GlassWidget::Count, spec.bounds, {}, theme.accent, 0.0f, 0, label)))
                painter_.DrawBadge(spec);
        }
    }
    if (glass_mode) {
        theme = content_theme;
        ApplyZoneSurface(theme, true, content_veil);
    }

    SettingsContentClip content_clip(dc, lay);
    if (!vm.settings_search_query.empty()) {
        dc->PushAxisAlignedClip(lay.content, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        painter_.DrawText(l10n::Get(l10n::StringId::SettingsFind) + L" · " + std::to_wstring(vm.settings_search_results.size()),
            D2D1::RectF(lay.content.left+20*scale_, lay.content_origin+20*scale_, lay.content.right-20*scale_, lay.content_origin+60*scale_), compositor_->HeaderFormat(), theme.text);
        if (vm.settings_search_results.empty()) painter_.DrawText(l10n::Get(l10n::StringId::SettingsNoMatches),
            D2D1::RectF(lay.content.left+20*scale_, lay.content_origin+76*scale_, lay.content.right-20*scale_, lay.content_origin+120*scale_), compositor_->TextFormat(), theme.text_secondary);
        if (vm.settings_search_results.empty()) {
            const auto clear_text = l10n::Get(l10n::StringId::Clear);
            glass::ButtonSpec clear;
            clear.bounds = lay.search_empty_clear;
            clear.text = clear_text;
            clear.state.hovered = IsHovered(vm, HitTestResult::SettingsSearchClear);
            painter_.DrawButton(clear);
        }
        // An accent picked for fills may be nearly as dark as a result card.
        // Adapt the matching glyphs once per pane, leaving the glass untouched.
        const auto match_ink = glass_mode || glass_style_.Active()
            ? GlassAccentInk(theme.accent, dark_ui, GlassLinearLuminance(theme.bg)) : theme.accent;
        for (size_t i = 0; i < lay.search_results.size(); ++i) {
            const auto& bounds = lay.search_results[i];
            const auto& result = vm.settings_search_results[i];
            if (bounds.bottom < lay.content.top || bounds.top > lay.content.bottom) continue;
            const bool selected = static_cast<int>(i) == vm.settings_search_selected;
            const bool hot = IsHovered(vm, HitTestResult::SettingsSearchResult, static_cast<int>(i));
            const bool pressed = hot && vm.button_pressed;
            if (!glass_style_.Widget(GlassWidget::Card, bounds, {}))
                painter_.FillRoundedRect(bounds, 8*scale_, theme.surface_card);
            if (selected || hot) {
                const auto tint = selected || pressed ? theme.accent : theme.text;
                painter_.FillRoundedRect(bounds, 9*scale_, WithAlpha(tint, pressed ? 0.22f : selected ? 0.14f : 0.05f));
            }
            if (selected && vm.settings_search_edit_visible) painter_.DrawFocusRing(bounds, 10*scale_);
            ComPtr<IDWriteTextLayout> matched_title;
            const float text_width = (std::max)(1.0f, bounds.right-bounds.left-28*scale_);
            if (SUCCEEDED(compositor_->DwriteFactory()->CreateTextLayout(result.title.c_str(), static_cast<UINT32>(result.title.size()),
                compositor_->TextFormat(), text_width, 28*scale_, &matched_title))) {
                matched_title->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                std::wstring folded = result.title, query = vm.settings_search_query;
                std::transform(folded.begin(), folded.end(), folded.begin(), towlower);
                std::transform(query.begin(), query.end(), query.begin(), towlower);
                MakeBrush(dc, match_ink, brAccent_);
                for (size_t start = 0; start < query.size();) {
                    while (start < query.size() && iswspace(query[start])) ++start;
                    size_t end = start;
                    while (end < query.size() && !iswspace(query[end])) ++end;
                    const auto token = query.substr(start, end-start);
                    if (!token.empty()) for (size_t pos = folded.find(token); pos != std::wstring::npos; pos = folded.find(token, pos+token.size())) {
                        const DWRITE_TEXT_RANGE range{static_cast<UINT32>(pos), static_cast<UINT32>(token.size())};
                        matched_title->SetDrawingEffect(brAccent_.get(), range);
                        matched_title->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, range);
                    }
                    start = end;
                }
                MakeBrush(dc, theme.text, brText_);
                compositor_->DrawTextLayout(D2D1::Point2F(bounds.left+14*scale_, bounds.top+6*scale_), matched_title.get(), brText_.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            painter_.DrawText(result.category, D2D1::RectF(bounds.left+14*scale_, bounds.top+34*scale_, bounds.right-14*scale_, bounds.bottom-6*scale_), compositor_->SmallFormat(), theme.text_secondary);
        }
        dc->PopAxisAlignedClip();
        if (lay.content_h > lay.content.bottom-lay.content.top) {
            auto bar = SettingsScrollbar(lay, scale_, vm);
            bar.offset = vm.settings_scroll;
            painter_.DrawScrollbar(bar);
        }
        return;
    }
    dc->PushAxisAlignedClip(lay.content, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (vm.settings_search_target && vm.settings_search_target_alpha > 0) {
        const float top = lay.content_origin + 20*scale_ + SettingsDestinationOffset(vm, vm.settings_search_target, rect.right, rect.bottom);
        MakeBrush(dc, WithAlpha(theme.accent, 0.65f*vm.settings_search_target_alpha), brAccent_);
        FillRoundedRect(dc, brAccent_.get(), lay.content.left+8*scale_, top, 4*scale_, 60*scale_, 2*scale_);
    }
    const float pad = 20.0f * scale_;
    const float origin = lay.content_origin;
    const float switch_w = 42.0f * scale_;
    const float switch_h = 32.0f * scale_;

    const auto page_title_id = vm.settings_page == 0 ? pulse::l10n::StringId::SettingsAppearance
        : vm.settings_page >= 9 ? kNav[(std::min)(vm.settings_page, kSettingsNavCount - 1)]
        : vm.settings_page == 1 ? pulse::l10n::StringId::SettingsSearchIndex
        : vm.settings_page == 2 ? pulse::l10n::StringId::SettingsContextMenu
        : vm.settings_page == 4 ? pulse::l10n::StringId::SettingsDuplicates
                                : pulse::l10n::StringId::SettingsAboutDiagnostics;
    MakeBrush(dc, theme.text, brText_);
    const std::wstring title = vm.settings_page == 2 || vm.settings_page == 6 ? std::wstring(sysctx_text::PageTitle())
        : vm.settings_page == 5 ? std::wstring(pack_text::Title())
        : vm.settings_page == 7 ? std::wstring(shortcuts_text::Title())
        : vm.settings_page == 8 ? l10n::Get(l10n::StringId::StoreTitle)
        : vm.settings_page == kSettingsPageAi ? std::wstring(ai_text::Title())
        : vm.settings_page == kSettingsPageAssistant ? asst_text::Title()
        : vm.settings_page == kSettingsPageNativeExtensions && !vm.native_settings_title.empty() ? vm.native_settings_title
        : l10n::Get(page_title_id);
    ComPtr<IDWriteTextLayout> title_layout;
    compositor_->DwriteFactory()->CreateTextLayout(title.c_str(), static_cast<UINT32>(title.size()),
        compositor_->HeaderFormat(), lay.page_heading.right-lay.page_heading.left, 40*scale_, &title_layout);
    if (title_layout.get() && !lay.ext_detail.on && !lay.native_head.on) {
        title_layout->SetFontSize(26*scale_, {0,static_cast<UINT32>(title.size())});
        title_layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, {0,static_cast<UINT32>(title.size())});
        compositor_->DrawTextLayout(D2D1::Point2F(lay.page_heading.left,lay.page_heading.top),title_layout.get(),brText_.get());
    }
    if (!lay.ext_detail.on && (vm.settings_page == 5 || vm.settings_page == 8 || vm.settings_page == kSettingsPageAi ||
        vm.settings_page == kSettingsPageAssistant ||
        (vm.settings_page == kSettingsPageNativeExtensions && vm.native_settings_title.empty())))
        painter_.DrawWrappedCaption(vm.settings_page == kSettingsPageNativeExtensions ? l10n::Get(l10n::StringId::NativeExtensionSettingsIntro).c_str()
                                    : vm.settings_page == kSettingsPageAssistant ? asst_text::Intro().c_str()
                                    : vm.settings_page == kSettingsPageAi ? ai_text::Intro()
                                    : vm.settings_page == 8 ? (vm.settings_store_browse ? l10n::Get(l10n::StringId::StoreIntro).c_str() : vm.settings_store_installed ? l10n::Get(l10n::StringId::StoreInstalledIntro).c_str() : pack_text::PacksIntro()) : pack_text::Intro(),
            D2D1::Point2F(lay.content.left+pad, origin+(vm.settings_page == kSettingsPageNativeExtensions &&
                lay.native_store_crumb.top > lay.page_heading.top ? 88 : 60)*scale_),
            lay.content.right-lay.content.left-2*pad, theme.text_secondary);
    if (vm.settings_page == kSettingsPageNativeExtensions && lay.native_head.on) DrawNativeSettingsHeader(vm, rect, theme);
    else if (vm.settings_page == kSettingsPageNativeExtensions && lay.native_store_crumb.right > lay.native_store_crumb.left) {
        // Back to the store: a chevron and the store's name, in the accent, with a hover plate.
        const auto crumb = lay.native_store_crumb;
        const bool hot = IsHovered(vm, HitTestResult::SettingsPackAction, static_cast<int>(PackAction::StoreBrowse));
        if (crumb.top == lay.page_heading.top) {
            glass_style_.Widget(GlassWidget::Button, crumb, {.hovered=hot, .pressed=hot && vm.button_pressed});
        } else if (hot) {
            MakeBrush(dc, theme.fill_hover, brFillHover_);
            FillRoundedRect(dc, brFillHover_.get(), crumb.left, crumb.top, crumb.right - crumb.left, crumb.bottom - crumb.top, 5*scale_);
        }
        const D2D1_COLOR_F link = dark_ui ? GlassAccentInk(theme.accent, true) : theme.accent;
        const float x = crumb.left + (crumb.top == lay.page_heading.top ? 12 : 4)*scale_;
        const float cy = (crumb.top+crumb.bottom)*0.5f;
        DrawStoreIcon(dc, StoreIcon::ChevronLeft, D2D1::RectF(x, cy-7*scale_, x+14*scale_, cy+7*scale_), link);
        painter_.DrawText(l10n::Get(l10n::StringId::StoreTitle), D2D1::RectF(x + 18*scale_, crumb.top, crumb.right, crumb.bottom),
                          compositor_->TextFormat(), link);
    }
    if (vm.settings_page == kSettingsPageNativeExtensions && vm.native_settings_empty && !lay.native_head.on) {
        // Nothing to configure yet: one glass card with the LiquidGlassUI empty state instead of a blank page.
        const float top = lay.native_settings_content.bottom > lay.native_settings_content.top
            ? lay.native_settings_content.top : origin + 116.0f * scale_;
        const bool with_store = lay.native_empty_store.right > lay.native_empty_store.left;
        const D2D1_RECT_F card = D2D1::RectF(lay.content.left + pad, top, lay.content.right - pad,
            with_store ? lay.native_empty_store.bottom + 34.0f * scale_
                       : (std::min)(lay.content.bottom - pad, top + 220.0f * scale_));
        if (with_store) {
            // A tinted puzzle badge, the title, one line on how pages appear, and the way to the store.
            if (!glass_style_.Widget(painter_.GlassWorkspace() ? GlassWidget::Sheet : GlassWidget::Card, card, {}))
                painter_.FillRoundedRect(card, theme.radius_control * scale_, theme.surface_card);
            const float cx = std::round((card.left + card.right) * 0.5f);
            const float rr = 32.0f * scale_, ccy = card.top + 36.0f * scale_ + rr;
            MakeBrush(dc, WithAlpha(theme.accent, dark_ui ? 0.20f : 0.12f), brFillHover_);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, ccy), rr, rr), brFillHover_.get());
            MakeBrush(dc, WithAlpha(theme.accent, dark_ui ? 0.34f : 0.22f), brAccent_);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, ccy), rr - 0.5f * scale_, rr - 0.5f * scale_), brAccent_.get(), 1.0f * scale_);
            const D2D1_COLOR_F ink = dark_ui ? WithAlpha(theme.text, 0.92f) : theme.accent;
            DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::Puzzle)),
                D2D1::RectF(cx - 14.0f * scale_, ccy - 14.0f * scale_, cx + 14.0f * scale_, ccy + 14.0f * scale_), ink, ink);
            const float ty = card.top + 120.0f * scale_;
            painter_.DrawText(l10n::Get(l10n::StringId::NativeExtensionSettingsEmpty),
                D2D1::RectF(card.left, ty, card.right, ty + 24.0f * scale_), compositor_->TextFormat(), theme.text,
                glass::HorizontalAlignment::Center);
            painter_.DrawText(l10n::Get(l10n::StringId::NativeExtensionSettingsEmptyDesc),
                D2D1::RectF(card.left, ty + 28.0f * scale_, card.right, ty + 48.0f * scale_), compositor_->SmallFormat(),
                theme.text_secondary, glass::HorizontalAlignment::Center);
            glass::ControlState go{};
            go.hovered = IsHovered(vm, HitTestResult::SettingsPackAction, static_cast<int>(PackAction::StoreBrowse));
            go.pressed = go.hovered && vm.button_pressed;
            painter_.DrawButton({lay.native_empty_store, l10n::Get(l10n::StringId::StoreBrowse), {},
                glass::ButtonKind::Primary, go});
        } else if (card.bottom - card.top > 150.0f * scale_) {
            if (!glass_style_.Widget(painter_.GlassWorkspace() ? GlassWidget::Sheet : GlassWidget::Card, card, {}))
                painter_.FillRoundedRect(card, theme.radius_control * scale_, theme.surface_card);
            const std::wstring empty_title = l10n::Get(l10n::StringId::NativeExtensionSettingsEmpty);
            painter_.DrawEmptyState({card, L"\xEA86", empty_title, {}});
        }
    }
    if ((IsGeneralSettingsPage(vm.settings_page) && vm.settings_page != 11) || vm.settings_page == 1)
        painter_.DrawText(l10n::Get(vm.settings_page == 0 ? l10n::StringId::SettingsAppearanceIntro
            : vm.settings_page == 9 ? l10n::StringId::SettingsFileListIntro
            : vm.settings_page == 10 ? l10n::StringId::SettingsTabsIntro
            : vm.settings_page == 11 ? l10n::StringId::SettingsSystemIntro
            : vm.settings_page == 12 ? l10n::StringId::SettingsFileOpsIntro
            : vm.settings_page == kSettingsPageUiLayout ? l10n::StringId::SettingsUiLayoutIntro : l10n::StringId::SettingsSearchIntro),
            // Redesigned pages: the lead line shares the page's centred column.
            IsCentredSettingsPage(vm.settings_page) ? D2D1::RectF(lay.page_heading.left,origin+60*scale_,lay.page_heading.right,origin+84*scale_)
                                  : D2D1::RectF(lay.content.left+pad,origin+60*scale_,lay.content.right-pad,origin+84*scale_),
            IsCentredSettingsPage(vm.settings_page) ? compositor_->TextFormat() : compositor_->SmallFormat(),theme.text_secondary);


    auto draw_card = [&](const D2D1_RECT_F& card) {
        if (!VisibleInContent(card, lay.content) || card.right <= card.left || card.bottom <= card.top) return;
        if (glass_style_.Widget(painter_.GlassWorkspace() ? GlassWidget::Sheet : GlassWidget::Card, card, {})) return;
        painter_.FillRoundedRect(card, 8*scale_, theme.fill_input);
        painter_.StrokeRoundedRect(card, 8*scale_, theme.stroke_card);
    };
    if (IsGeneralSettingsPage(vm.settings_page)) {
        DrawSettingsCore(vm, rect, theme);
    } else if (vm.settings_page == 1) {
        DrawSettingsCore(vm, rect, theme);
        if (vm.settings_expanded & 2u) {
        glass::InfoBarSpec info;
        info.bounds = lay.index_info;
        info.title = pulse::l10n::Get((vm.settings_index_service || vm.settings_index_installed)
            ? pulse::l10n::StringId::SettingsFullIndex
            : pulse::l10n::StringId::SettingsUserIndex);
        info.message = vm.settings_index_service
            ? pulse::l10n::Get(pulse::l10n::StringId::SettingsFullIndexDesc)
            : pulse::l10n::Get(vm.settings_index_installed
                ? pulse::l10n::StringId::SettingsServiceWaiting
                : pulse::l10n::StringId::SettingsUserIndexDesc);
        info.kind = vm.settings_index_error.empty() ? glass::InfoBarKind::Informational
                                                     : glass::InfoBarKind::Error;
        if (!vm.settings_index_error.empty()) info.message = vm.settings_index_error;
        else if (vm.settings_index_migrating)
            info.message = pulse::l10n::Get(pulse::l10n::StringId::IndexMigratingShort);
        info.show_close = false;
        painter_.DrawInfoBar(info);


        draw_card(lay.index_status);
        MakeBrush(dc, theme.text, brText_);
        DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                     pulse::l10n::Get(pulse::l10n::StringId::IndexStatus),
                     lay.index_status.left + 16.0f * scale_, lay.index_status.top + 12.0f * scale_,
                     lay.index_status.right - lay.index_status.left - 32.0f * scale_, 22.0f * scale_);
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), vm.settings_index_status,
                     lay.index_status.left + 16.0f * scale_, lay.index_status.top + 40.0f * scale_,
                     lay.index_status.right - lay.index_status.left - 32.0f * scale_, 24.0f * scale_);

        draw_card(lay.index_path);
        MakeBrush(dc, theme.text, brText_);
        DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                     pulse::l10n::Get(pulse::l10n::StringId::IndexLocation),
                     lay.index_path.left + 16.0f * scale_, lay.index_path.top + 8.0f * scale_,
                     100.0f * scale_, 22.0f * scale_);
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), vm.settings_index_path,
                     lay.index_path.left + 16.0f * scale_, lay.index_path.top + 32.0f * scale_,
                     lay.index_action[0].top > lay.index_path.top + 60.0f * scale_
                         ? lay.index_path.right - lay.index_path.left - 32.0f * scale_
                         : lay.index_action[2].left - lay.index_path.left - 28.0f * scale_,
                     20.0f * scale_);
        const std::wstring actions[] = {
            pulse::l10n::Get(pulse::l10n::StringId::Rebuild),
            pulse::l10n::Get(pulse::l10n::StringId::OpenLocation),
            pulse::l10n::Get(vm.settings_index_service
                ? pulse::l10n::StringId::ChangeLocation
                : pulse::l10n::StringId::InstallService),
        };
        for (int i = 0; i < 3; ++i) {
            glass::ControlState st{};
            st.enabled = (i == 2 || vm.settings_index_service) && (!vm.settings_index_migrating || i == 1);
            st.hovered = st.enabled && IsHovered(vm, HitTestResult::SettingsIndexAction, i);
            painter_.DrawButton({ lay.index_action[i], actions[i], {},
                                  i == 2 ? glass::ButtonKind::Primary : glass::ButtonKind::Standard,
                                  st });
        }

        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        const float header_y = lay.index_volume_rows.empty()
            ? lay.index_path.bottom + 18.0f * scale_
            : lay.index_volume_rows.front().top - 30.0f * scale_;
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                     pulse::l10n::Get(pulse::l10n::StringId::LocalDrives),
                     lay.content.left + pad, header_y, 200.0f * scale_, 22.0f * scale_);
        for (size_t i = 0; i < vm.settings_index_volumes.size() && i < lay.index_volume_rows.size(); ++i) {
            const auto& volume = vm.settings_index_volumes[i];
            const auto& row = lay.index_volume_rows[i];
            if (IsHovered(vm, HitTestResult::SettingsIndexVolume, static_cast<int>(i))) {
                MakeBrush(dc, theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), row.left, row.top,
                                row.right - row.left, row.bottom - row.top, 6.0f * scale_);
            }
            glass::ControlState check{};
            check.checked = volume.checked;
            check.enabled = volume.enabled && !volume.pending;
            check.hovered = IsHovered(vm, HitTestResult::SettingsIndexVolume, static_cast<int>(i));
            painter_.DrawCheckBox(D2D1::RectF(row.left + 12.0f * scale_, row.top,
                                              row.left + 44.0f * scale_, row.bottom), L"", check);
            const float badge_h = 22.0f * scale_;
            const float badge_w = volume.state.empty() ? 0.0f
                : (std::min)(painter_.MeasureBadgeWidth(volume.state), 148.0f * scale_);
            const float text_w = (std::max)(40.0f * scale_,
                row.right - row.left - 60.0f * scale_ - (badge_w > 0 ? badge_w + 16.0f * scale_ : 0));
            MakeBrush(dc, check.enabled ? theme.text : theme.text_disabled, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(), volume.title,
                         row.left + 48.0f * scale_, row.top + 6.0f * scale_,
                         text_w, 22.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), volume.detail,
                         row.left + 48.0f * scale_, row.top + 30.0f * scale_,
                         text_w, 18.0f * scale_);
            if (badge_w > 0.0f) {
                const float badge_x = row.right - 12.0f * scale_ - badge_w;
                const float badge_y = row.top + ((row.bottom - row.top) - badge_h) * 0.5f;
                painter_.DrawBadge({ D2D1::RectF(badge_x, badge_y,
                                                 badge_x + badge_w, badge_y + badge_h),
                                     volume.state, IndexVolumeBadgeKind(volume.raw_state.empty() ? volume.state : volume.raw_state) });
            }
            MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
            FillRect(dc, brStrokeDivider_.get(), row.left + 12.0f * scale_, row.bottom - 1.0f,
                     row.right - row.left - 24.0f * scale_, 1.0f);
        }

        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                     pulse::l10n::Get(pulse::l10n::StringId::Exclusions),
                     lay.content.left + pad, lay.index_exclude_action.top + 5.0f * scale_,
                     160.0f * scale_, 22.0f * scale_);
        glass::ControlState add_exclude{};
        add_exclude.enabled = vm.settings_index_service;
        add_exclude.hovered = add_exclude.enabled &&
            IsHovered(vm, HitTestResult::SettingsIndexExcludeAction, 0);
        painter_.DrawButton({ lay.index_exclude_action,
                              pulse::l10n::Get(pulse::l10n::StringId::AddFolder), {},
                              glass::ButtonKind::Primary, add_exclude });
        if (vm.settings_index_system_known &&
            lay.index_system_card.bottom > lay.index_system_card.top) {
            draw_card(lay.index_system_card);
            const auto& row = lay.index_system_row;
            const bool service = vm.settings_index_service;
            const bool on = vm.settings_index_exclude_system;
            if (service && IsHovered(vm, HitTestResult::SettingsIndexExcludeAction, 1)) {
                MakeBrush(dc, theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), row.left + 4.0f * scale_, row.top + 4.0f * scale_,
                                row.right - row.left - 8.0f * scale_, 52.0f * scale_, 6.0f * scale_);
            }
            {
                // Outlined shield, matching the 16-DIP row icons.
                Microsoft::WRL::ComPtr<ID2D1Factory> factory;
                dc->GetFactory(&factory);
                Microsoft::WRL::ComPtr<ID2D1PathGeometry> shield;
                Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                if (factory && SUCCEEDED(factory->CreatePathGeometry(&shield)) &&
                    SUCCEEDED(shield->Open(&sink))) {
                    const float u = scale_;
                    const float ox = row.left + 16.0f * scale_, oy = row.top + 15.0f * scale_;
                    const auto P = [&](float x, float y) { return D2D1::Point2F(ox + x * u, oy + y * u); };
                    sink->BeginFigure(P(8.0f, 1.8f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(P(13.0f, 3.6f));
                    sink->AddLine(P(13.0f, 7.6f));
                    sink->AddBezier(D2D1::BezierSegment(P(13.0f, 10.7f), P(10.9f, 13.0f), P(8.0f, 14.2f)));
                    sink->AddBezier(D2D1::BezierSegment(P(5.1f, 13.0f), P(3.0f, 10.7f), P(3.0f, 7.6f)));
                    sink->AddLine(P(3.0f, 3.6f));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->BeginFigure(P(5.8f, 8.0f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(P(7.4f, 9.6f));
                    sink->AddLine(P(10.4f, 6.6f));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) {
                        MakeBrush(dc, on ? theme.accent : theme.text_secondary, brAccent_);
                        dc->DrawGeometry(shield.Get(), brAccent_.get(), 1.2f * scale_);
                    }
                }
            }
            const float text_left = row.left + 48.0f * scale_;
            const float text_w = (std::max)(40.0f * scale_, row.right - text_left - 32.0f * scale_ - switch_w);
            MakeBrush(dc, service ? theme.text : theme.text_disabled, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsSystemFolders),
                         text_left, row.top + 10.0f * scale_, text_w, 22.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsSystemFoldersDesc),
                         text_left, row.top + 33.0f * scale_, text_w, 18.0f * scale_);
            glass::ControlState sw{};
            sw.checked = on;
            sw.enabled = service;
            sw.hovered = service && IsHovered(vm, HitTestResult::SettingsIndexExcludeAction, 1);
            controls.Switch(sw, SettingsGlassControls::Group::Index, 1);
            painter_.DrawSwitch(D2D1::RectF(row.right - 16.0f * scale_ - switch_w,
                                            row.top + 30.0f * scale_ - switch_h * 0.5f,
                                            row.right - 16.0f * scale_,
                                            row.top + 30.0f * scale_ + switch_h * 0.5f),
                                L"", sw);
            for (int g = 0; g < kSystemGroupRows; ++g) {
                const auto& chip = lay.index_system_chip[g];
                if (chip.right <= chip.left) continue;
                painter_.DrawBadge({ chip, pulse::l10n::Get(SystemGroupLabel(g)),
                                     on ? glass::BadgeKind::Accent : glass::BadgeKind::Neutral });
            }
            {
                const auto& more = lay.index_system_more;
                if (IsHovered(vm, HitTestResult::SettingsIndexExcludeAction, 2)) {
                    MakeBrush(dc, theme.fill_hover, brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), more.left, more.top,
                                    more.right - more.left, more.bottom - more.top, 4.0f * scale_);
                }
                MakeBrush(dc, theme.accent, brAccent_);
                DrawTextRect(dc, compositor_->SmallFormat(), brAccent_.get(),
                             pulse::l10n::Get(pulse::l10n::StringId::SettingsSystemCustomize),
                             more.left + 6.0f * scale_, more.top + 5.0f * scale_,
                             more.right - more.left - 20.0f * scale_, 18.0f * scale_);
                const float cx = more.right - 10.0f * scale_;
                const float cy = (more.top + more.bottom) * 0.5f;
                const float d = vm.settings_index_system_expanded ? -2.5f * scale_ : 2.5f * scale_;
                dc->DrawLine(D2D1::Point2F(cx - 3.5f * scale_, cy - d * 0.6f), D2D1::Point2F(cx, cy + d * 0.8f),
                             brAccent_.get(), 1.3f * scale_);
                dc->DrawLine(D2D1::Point2F(cx, cy + d * 0.8f), D2D1::Point2F(cx + 3.5f * scale_, cy - d * 0.6f),
                             brAccent_.get(), 1.3f * scale_);
            }
            for (int g = 0; g < kSystemGroupRows && vm.settings_index_system_expanded; ++g) {
                const auto& group = lay.index_system_group[g];
                if (group.bottom <= group.top) continue;
                const bool locked = g >= kSystemGroupConfigurable;
                const bool group_enabled = service && on && !locked;
                MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
                FillRect(dc, brStrokeDivider_.get(), group.left, group.top, group.right - group.left, 1.0f);
                if (group_enabled && IsHovered(vm, HitTestResult::SettingsIndexExcludeAction, 10 + g)) {
                    MakeBrush(dc, theme.fill_hover, brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), group.left, group.top + 2.0f * scale_,
                                    group.right - group.left, group.bottom - group.top - 4.0f * scale_,
                                    6.0f * scale_);
                }
                glass::ControlState check{};
                check.checked = on && SystemGroupEnabled(vm, g);
                check.enabled = group_enabled;
                check.hovered = group_enabled && IsHovered(vm, HitTestResult::SettingsIndexExcludeAction, 10 + g);
                painter_.DrawCheckBox(D2D1::RectF(group.left + 4.0f * scale_, group.top,
                                                  group.left + 36.0f * scale_, group.bottom), L"", check);
                const float label_left = group.left + 44.0f * scale_;
                const auto label = pulse::l10n::Get(SystemGroupLabel(g));
                MakeBrush(dc, locked || !on ? theme.text_secondary : theme.text, brText_);
                DrawTextRect(dc, compositor_->TextFormat(), brText_.get(), label,
                             label_left, group.top + 6.0f * scale_,
                             group.right - label_left - 8.0f * scale_, 22.0f * scale_);
                if (locked) {
                    const auto always = pulse::l10n::Get(pulse::l10n::StringId::SettingsSystemAlways);
                    const float bw = painter_.MeasureBadgeWidth(always);
                    const float bx = group.right - 8.0f * scale_ - bw;
                    painter_.DrawBadge({ D2D1::RectF(bx, group.top + 15.0f * scale_, bx + bw,
                                                     group.top + 37.0f * scale_),
                                         always, glass::BadgeKind::Neutral });
                }
                MakeBrush(dc, theme.text_secondary, brTextSecondary_);
                DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), SystemGroupDetail(g),
                             label_left, group.top + 29.0f * scale_,
                             group.right - label_left - 8.0f * scale_, 18.0f * scale_);
            }
            if (!lay.index_exclude_rows.empty()) {
                MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
                FillRect(dc, brStrokeDivider_.get(), lay.index_system_card.left + 12.0f * scale_,
                         lay.index_exclude_rows.front().top,
                         lay.index_system_card.right - lay.index_system_card.left - 24.0f * scale_, 1.0f);
            }
        }
        if (vm.settings_index_excluded_paths.empty() &&
            lay.index_exclude_empty.bottom > lay.index_exclude_empty.top) {
            draw_card(lay.index_exclude_empty);
            const float art_top = lay.index_exclude_empty.top + 8.0f * scale_;
            const float art_bottom = lay.index_exclude_empty.bottom - 48.0f * scale_;
            const D2D1_RECT_F art = D2D1::RectF(lay.index_exclude_empty.left + 16.0f * scale_,
                                                art_top,
                                                lay.index_exclude_empty.right - 16.0f * scale_,
                                                art_bottom);
            const float svg_opacity = 1.0f;
            if (!DrawExcludeEmptySvg(art, svg_opacity)) {
                glass::EmptyStateSpec fallback;
                fallback.bounds = art;
                fallback.glyph = L"\xE738";
                fallback.title = pulse::l10n::Get(pulse::l10n::StringId::NoExcludedFolders);
                painter_.DrawEmptyState(fallback);
            } else {
                const D2D1_RECT_F caption = D2D1::RectF(
                    lay.index_exclude_empty.left + 16.0f * scale_,
                    art_bottom + 6.0f * scale_,
                    lay.index_exclude_empty.right - 16.0f * scale_,
                    lay.index_exclude_empty.bottom - 12.0f * scale_);
                painter_.DrawText(
                    pulse::l10n::Get(pulse::l10n::StringId::NoExcludedFoldersDesc),
                    caption, compositor_->SmallFormat(), theme.text_secondary,
                    glass::HorizontalAlignment::Center);
            }
        }
        for (size_t i = 0; i < vm.settings_index_excluded_paths.size() &&
                           i < lay.index_exclude_rows.size() &&
                           i < lay.index_exclude_remove.size(); ++i) {
            const auto& row = lay.index_exclude_rows[i];
            const auto& remove_rc = lay.index_exclude_remove[i];
            if (IsHovered(vm, HitTestResult::SettingsIndexExcludeRemove, static_cast<int>(i))) {
                MakeBrush(dc, theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), row.left, row.top,
                                row.right - row.left, row.bottom - row.top, 6.0f * scale_);
            }
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->SmallFormat(), brText_.get(),
                         vm.settings_index_excluded_paths[i],
                         row.left + 16.0f * scale_, row.top + 17.0f * scale_,
                         std::max(40.0f * scale_, remove_rc.left - 8.0f * scale_ -
                                  (row.left + 16.0f * scale_)), 22.0f * scale_);
            glass::ControlState remove{};
            remove.enabled = vm.settings_index_service;
            remove.hovered = remove.enabled &&
                IsHovered(vm, HitTestResult::SettingsIndexExcludeRemove, static_cast<int>(i));
            painter_.DrawButton({ remove_rc,
                                  pulse::l10n::Get(pulse::l10n::StringId::Remove), {},
                                  glass::ButtonKind::Standard, remove });
        }

        const float network_header_y = lay.network_action[0].top + 5.0f * scale_;
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                     pulse::l10n::Get(pulse::l10n::StringId::ServerFolders),
                     lay.content.left + pad, network_header_y, 160.0f * scale_, 22.0f * scale_);
        const std::wstring network_actions[] = {
            pulse::l10n::Get(pulse::l10n::StringId::AddFolder),
            pulse::l10n::Get(pulse::l10n::StringId::Rescan),
        };
        for (int i = 0; i < 2; ++i) {
            glass::ControlState state{};
            state.enabled = i == 0 || !vm.settings_network_roots.empty();
            state.hovered = state.enabled && IsHovered(vm, HitTestResult::SettingsNetworkAction, i);
            painter_.DrawButton({ lay.network_action[i], network_actions[i], {},
                                  i == 0 ? glass::ButtonKind::Primary : glass::ButtonKind::Standard,
                                  state });
        }
        if (vm.settings_network_roots.empty()) {
            const float empty_y = lay.network_action[0].bottom + 10.0f * scale_;
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::NoServerFoldersDesc),
                         lay.content.left + pad, empty_y,
                         lay.content.right - lay.content.left - pad * 2, 22.0f * scale_);
        }
        for (size_t i = 0; i < vm.settings_network_roots.size() && i < lay.network_rows.size(); ++i) {
            const auto& network = vm.settings_network_roots[i];
            const auto& row = lay.network_rows[i];
            draw_card(row);
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(), network.path,
                         row.left + 16.0f * scale_, row.top + 8.0f * scale_,
                         (std::max)(40.0f * scale_,
                                    (i < lay.network_remove.size()
                                         ? lay.network_remove[i].left - 8.0f * scale_
                                         : row.right - 12.0f * scale_) -
                                        (row.left + 16.0f * scale_)),
                         22.0f * scale_);
            MakeBrush(dc, network.online ? theme.text_secondary : theme.text_disabled,
                      brTextSecondary_);
            const std::wstring detail = network.detail.empty() ? network.state
                                                               : network.state + L" · " + network.detail;
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), detail,
                         row.left + 16.0f * scale_, row.top + 34.0f * scale_,
                         (std::max)(40.0f * scale_,
                                    (i < lay.network_remove.size()
                                         ? lay.network_remove[i].left - 8.0f * scale_
                                         : row.right - 12.0f * scale_) -
                                        (row.left + 16.0f * scale_)),
                         18.0f * scale_);
            glass::ControlState remove{};
            remove.enabled = true;
            remove.hovered = remove.enabled &&
                IsHovered(vm, HitTestResult::SettingsNetworkRemove, static_cast<int>(i));
            painter_.DrawButton({ lay.network_remove[i],
                                  pulse::l10n::Get(pulse::l10n::StringId::Remove), {},
                                  glass::ButtonKind::Standard, remove });
        }
        }
    } else if (vm.settings_page == 2) {
        DrawSettingsContext(vm,rect,theme);
    } else if (vm.settings_page == 3) {

        draw_card(lay.about_card);
        {
            const D2D1_RECT_F& card = lay.about_card;
            const float x0 = card.left + 16.0f * scale_;
            const float inner_w = card.right - card.left - 32.0f * scale_;
            const bool hero = lay.about_action[0].top < card.top + 40*scale_;
            float tx = x0;
            if (hero) {
                if (auto* logo = LogoBitmap()) {
                    const auto lens = D2D1::RectF(x0,card.top+12*scale_,x0+44*scale_,card.top+56*scale_);
                    glass_style_.Widget(GlassWidget::Button,lens,{});
                    dc->DrawBitmap(logo,D2D1::RectF(lens.left+9*scale_,lens.top+9*scale_,lens.right-9*scale_,lens.bottom-9*scale_),
                                   1.0f,D2D1_INTERPOLATION_MODE_LINEAR,nullptr,nullptr);
                    tx += 56*scale_;
                }
                glass_style_.Widget(GlassWidget::Divider,
                    D2D1::RectF(x0,card.top+65*scale_,x0+inner_w,card.top+67*scale_),{});
            }
            const float tw = hero ? lay.about_action[0].left-tx-12*scale_ : inner_w;
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::AboutPulse),
                         tx, card.top + 12.0f * scale_, tw, 24.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::AboutTagline),
                         tx, card.top + 38.0f * scale_, tw, 20.0f * scale_);
            const auto& rows = vm.settings_about_rows;
            const bool two_columns = AboutTwoColumns(card.right - card.left, scale_);
            const size_t lines = AboutRowLines(vm, card.right - card.left, scale_);
            const float col_w = two_columns ? inner_w * 0.5f : inner_w;
            const float label_w = (std::min)(96.0f * scale_, col_w * 0.4f);
            const float value_w = (std::max)(0.0f, col_w - label_w - 12.0f * scale_);
            IDWriteTextFormat* small_fmt = compositor_->SmallFormat();
            const auto measure = [&](const std::wstring& t) {
                return MeasureTextWidth(compositor_->DwriteFactory(), small_fmt, t);
            };
            MakeBrush(dc, theme.text, brText_);
            for (size_t i = 0; lines > 0 && i < rows.size(); ++i) {
                const float col = two_columns ? static_cast<float>(i / lines) : 0.0f;
                const float row = static_cast<float>(two_columns ? i % lines : i);
                const float rx = x0 + col * col_w;
                const float ry = card.top + (hero ? 76.0f : 66.0f) * scale_ + row * kAboutRowDip * scale_;
                DrawTextRect(dc, small_fmt, brTextSecondary_.get(), rows[i].first,
                             rx, ry, label_w, 22.0f * scale_);
                DrawTextRect(dc, small_fmt, brText_.get(), FitEndEllipsis(rows[i].second, value_w, measure),
                             rx + label_w, ry, value_w, 22.0f * scale_);
            }
            static constexpr pulse::l10n::StringId kAboutActions[] = {
                pulse::l10n::StringId::AboutCopyInfo,
                pulse::l10n::StringId::AboutHomepage,
            };
            for (int i = 0; i < 2; ++i) {
                glass::ControlState state{};
                state.enabled = true;
                state.hovered = IsHovered(vm, HitTestResult::SettingsAboutAction, i);
                // "Copy info" confirms in place (check + "Copied") instead of a toast.
                const bool copied = copy_feedback_.Elapsed(
                    static_cast<int>(HitTestResult::SettingsAboutAction), i, GetTickCount64()) >= 0;
                painter_.DrawButton({lay.about_action[i],
                                     pulse::l10n::Get(copied ? pulse::l10n::StringId::CopiedShort
                                                             : kAboutActions[i]),
                                     copied ? std::wstring_view(L"\xE73E") : std::wstring_view{},
                                     glass::ButtonKind::Standard, state});
            }
        }

        const bool paired_apps = lay.apps_row[1].left > lay.apps_row[0].right;
        if (!paired_apps) draw_card(lay.apps_card);
        {
            const D2D1_RECT_F& card = lay.apps_card;
            const float x0 = card.left + 16.0f * scale_;
            const float inner_w = card.right - card.left - 32.0f * scale_;
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::AboutMoreApps),
                         x0, card.top + 12.0f * scale_, inner_w, 24.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::AboutMoreAppsDesc),
                         x0, card.top + 38.0f * scale_, inner_w, 20.0f * scale_);
            struct RecommendedApp {
                const wchar_t* glyph;
                const wchar_t* name;
                pulse::l10n::StringId description;
            };
            static constexpr RecommendedApp kApps[] = {
                {L"\uE8A5", L"LumenPDF", pulse::l10n::StringId::AboutLumenPdfDesc},
                {L"\uE722", L"LumaShot", pulse::l10n::StringId::AboutLumaShotDesc},
            };
            IDWriteTextFormat* small_fmt = compositor_->SmallFormat();
            const auto measure = [&](const std::wstring& t) {
                return MeasureTextWidth(compositor_->DwriteFactory(), small_fmt, t);
            };
            for (int i = 0; i < 2; ++i) {
                const D2D1_RECT_F& row = lay.apps_row[i];
                if (!VisibleInContent(row, lay.content)) continue;
                if (paired_apps) {
                    draw_card(row);
                    if (IsHovered(vm,HitTestResult::SettingsAboutAction,3+i))
                        painter_.FillRoundedRect(row,21*scale_,WithAlpha(theme.accent,0.1f));
                } else if (IsHovered(vm, HitTestResult::SettingsAboutAction, 3 + i)) {
                    MakeBrush(dc, theme.fill_hover, brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), row.left, row.top,
                                    row.right - row.left, row.bottom - row.top, 4.0f * scale_);
                }
                painter_.DrawGlyph(kApps[i].glyph,
                                   D2D1::RectF(row.left + 8.0f * scale_, row.top,
                                               row.left + 40.0f * scale_, row.bottom),
                                   theme.accent);
                const float tx = row.left + 48.0f * scale_;
                const float tw = (std::max)(0.0f, row.right - 44.0f * scale_ - tx);
                DrawTextRect(dc, compositor_->TextFormat(), brText_.get(), kApps[i].name,
                             tx, row.top + 6.0f * scale_, tw, 22.0f * scale_);
                if (paired_apps)
                    painter_.DrawWrappedCaption(l10n::Get(kApps[i].description),{tx,row.top+30*scale_},tw,theme.text_secondary);
                else {
                    DrawTextRect(dc, small_fmt, brTextSecondary_.get(),
                                 FitEndEllipsis(pulse::l10n::Get(kApps[i].description), tw, measure),
                                 tx, row.top + 28.0f * scale_, tw, 20.0f * scale_);
                }
                painter_.DrawGlyph(L"\uE8A7",
                                   D2D1::RectF(row.right - 36.0f * scale_, row.top,
                                               row.right - 12.0f * scale_, row.bottom),
                                   theme.text_secondary);
            }
        }

        draw_card(lay.diagnostics_card);
        // Glass header (wide): icon, title and caption left, the buttons on the title line.
        const bool diag_glass = lay.diagnostics_action[0].top < lay.diagnostics_perf.top;
        const auto card_icon = [&](const D2D1_RECT_F& c, command_icons::Icon icon) {
            DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(icon)),
                D2D1::RectF(c.left + 19.0f * scale_, c.top + 22.0f * scale_, c.left + 37.0f * scale_, c.top + 40.0f * scale_),
                theme.text_secondary, theme.text_secondary);
        };
        const float diag_x = lay.diagnostics_card.left + (diag_glass ? 54.0f : 16.0f) * scale_;
        const float diag_r = diag_glass ? lay.diagnostics_action[0].left - 16.0f * scale_ : lay.diagnostics_card.right - 16.0f * scale_;
        if (diag_glass) card_icon(lay.diagnostics_card, command_icons::Icon::Wrench);
        MakeBrush(dc, theme.text, brText_);
        DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                     pulse::l10n::Get(pulse::l10n::StringId::Diagnostics),
                     diag_x, lay.diagnostics_card.top + (diag_glass ? 20.0f : 12.0f) * scale_,
                     (std::max)(0.0f, diag_r - diag_x), 22.0f * scale_);
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        const std::wstring diagnostics_status = vm.settings_diagnostics_exporting
            ? pulse::l10n::Get(pulse::l10n::StringId::DiagnosticsExporting)
            : pulse::l10n::Get(pulse::l10n::StringId::DiagnosticsDesc);
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), diagnostics_status,
                     diag_x, lay.diagnostics_card.top + (diag_glass ? 44.0f : 40.0f) * scale_,
                     (std::max)(0.0f, diag_r - diag_x), (diag_glass ? 20.0f : 42.0f) * scale_);
        if (diag_glass)
            FillRect(dc, brStrokeDivider_.get(), lay.diagnostics_card.left + 20.0f * scale_, lay.diagnostics_perf.top,
                     lay.diagnostics_card.right - lay.diagnostics_card.left - 40.0f * scale_, 1);
        {
            const D2D1_RECT_F& row = lay.diagnostics_perf;
            if (IsHovered(vm, HitTestResult::SettingsToggle, 4)) {
                MakeBrush(dc, theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), row.left + 4.0f * scale_, row.top,
                                row.right - row.left - 8.0f * scale_, row.bottom - row.top,
                                4.0f * scale_);
            }
            const float px = diag_glass ? 54.0f * scale_ : 16.0f * scale_;
            if (diag_glass)
                DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::Timer)),
                    D2D1::RectF(row.left + 19.0f * scale_, row.top + 19.0f * scale_, row.left + 37.0f * scale_, row.top + 37.0f * scale_),
                    theme.text_secondary, theme.text_secondary);
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsShowPerformance),
                         row.left + px, row.top + 8.0f * scale_,
                         row.right - row.left - px - 64.0f * scale_, 22.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsShowPerformanceDesc),
                         row.left + px, row.top + 30.0f * scale_,
                         row.right - row.left - px - 64.0f * scale_, 18.0f * scale_);
            glass::ControlState st{};
            st.checked = vm.settings_show_performance;
            st.hovered = IsHovered(vm, HitTestResult::SettingsToggle, 4);
            controls.Switch(st, SettingsGlassControls::Group::Toggle, 4);
            painter_.DrawSwitch(D2D1::RectF(row.right - 16.0f * scale_ - switch_w,
                                            row.top + (56.0f * scale_ - switch_h) * 0.5f,
                                            row.right - 16.0f * scale_,
                                            row.top + (56.0f * scale_ + switch_h) * 0.5f),
                                L"", st);
        }
        static constexpr pulse::l10n::StringId kDiagnosticsActions[] = {
            pulse::l10n::StringId::OpenDiagnostics,
            pulse::l10n::StringId::ClearDiagnostics,
            pulse::l10n::StringId::ExportDiagnostics,
        };
        for (int i = 0; i < 3; ++i) {
            glass::ControlState state{};
            state.enabled = !vm.settings_diagnostics_exporting;
            state.hovered = state.enabled &&
                IsHovered(vm, HitTestResult::SettingsDiagnosticsAction, i);
            painter_.DrawButton({lay.diagnostics_action[i],
                pulse::l10n::Get(kDiagnosticsActions[i]), {},
                glass::ButtonKind::Standard, state});
        }

        if (lay.transfer_card.bottom > lay.transfer_card.top) {
            // 备份与迁移: export / import settings, restore the pre-import backup.
            const D2D1_RECT_F& card = lay.transfer_card;
            const bool tr_glass = lay.transfer_action[0].right > lay.transfer_action[0].left &&
                                  lay.transfer_action[0].top < card.top + 60.0f * scale_;
            const float tx = card.left + (tr_glass ? 54.0f : 16.0f) * scale_;
            const float text_w = (std::max)(0.0f, (tr_glass ? lay.transfer_action[0].left - 16.0f * scale_
                                                            : card.right - 16.0f * scale_) - tx);
            const float ty = tr_glass ? 8.0f * scale_ : 0.0f;   // glass header sits 8 lower
            const bool has_status = vm.settings_transfer_busy || vm.settings_transfer_pending || vm.settings_transfer_backup;
            // Glass: the caption fills exactly the measured block the layout reserved.
            const float desc_h = tr_glass ? (std::max)(20.0f * scale_, card.bottom - card.top - 44.0f * scale_ - 22.0f * scale_ -
                                                       (has_status ? 26.0f * scale_ : 0.0f)) : 40.0f * scale_;
            draw_card(card);
            if (tr_glass) card_icon(card, command_icons::Icon::Export);
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsTransfer),
                         tx, card.top + 12.0f * scale_ + ty, text_w, 22.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsTransferDesc),
                         tx, card.top + 40.0f * scale_ + (tr_glass ? 4.0f * scale_ : 0.0f), text_w, desc_h);
            std::wstring status;
            if (vm.settings_transfer_busy) {
                status = pulse::l10n::Get(pulse::l10n::StringId::SettingsTransferBusy);
            } else if (vm.settings_transfer_pending) {
                status = pulse::l10n::Get(pulse::l10n::StringId::SettingsTransferPending);
            } else if (vm.settings_transfer_backup) {
                status = pulse::l10n::Get(pulse::l10n::StringId::SettingsTransferBackupFrom);
                const size_t at = status.find(L"{time}");
                if (at != std::wstring::npos) status.replace(at, 6, vm.settings_transfer_backup_time);
            }
            if (!status.empty()) {
                MakeBrush(dc, vm.settings_transfer_pending ? theme.text : theme.text_secondary,
                          brTextSecondary_);
                DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), status,
                             tx, tr_glass ? card.top + 50.0f * scale_ + desc_h : card.top + 80.0f * scale_, text_w, 20.0f * scale_);
            }
            static constexpr pulse::l10n::StringId kTransferActions[] = {
                pulse::l10n::StringId::SettingsExportButton,
                pulse::l10n::StringId::SettingsImportButton,
                pulse::l10n::StringId::SettingsRestoreBackup,
            };
            for (int i = 0; i < 3; ++i) {
                const D2D1_RECT_F& button = lay.transfer_action[i];
                if (button.right <= button.left) continue;
                glass::ControlState state{};
                state.enabled = !vm.settings_transfer_busy;
                state.hovered = state.enabled &&
                    IsHovered(vm, HitTestResult::SettingsDiagnosticsAction, 3 + i);
                const bool restart = i == 2 && vm.settings_transfer_pending;
                painter_.DrawButton({button,
                    pulse::l10n::Get(restart ? pulse::l10n::StringId::SettingsRestartNow
                                             : kTransferActions[i]), {},
                    restart ? glass::ButtonKind::Primary : glass::ButtonKind::Standard, state});
            }
        }

        if (lay.tips_card.bottom > lay.tips_card.top) {
            // 新手提示: the hint switch and, beneath it, 重新显示.
            draw_card(lay.tips_card);
            const D2D1_RECT_F& card = lay.tips_card;
            if (diag_glass)
                DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::Help)),
                    D2D1::RectF(card.left + 19.0f * scale_, card.top + 14.0f * scale_, card.left + 37.0f * scale_, card.top + 32.0f * scale_),
                    theme.text_secondary, theme.text_secondary);
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsSecTips),
                         card.left + (diag_glass ? 54.0f : 16.0f) * scale_, card.top + 12.0f * scale_,
                         card.right - card.left - 32.0f * scale_, 22.0f * scale_);
            auto tip_row = [&](const D2D1_RECT_F& row, const wchar_t* icon, const std::wstring& title,
                               const std::wstring& desc, float text_right) {
                DrawIconText(row.left + 16.0f * scale_, row.top, 24.0f * scale_, row.bottom - row.top,
                             icon, L"", theme.text_secondary, 0.85f);
                MakeBrush(dc, theme.text, brText_);
                DrawTextRect(dc, compositor_->TextFormat(), brText_.get(), title,
                             row.left + 52.0f * scale_, row.top + 11.0f * scale_, text_right - row.left - 52.0f * scale_, 22.0f * scale_);
                MakeBrush(dc, theme.text_secondary, brTextSecondary_);
                DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), desc,
                             row.left + 52.0f * scale_, row.top + 33.0f * scale_, text_right - row.left - 52.0f * scale_, 20.0f * scale_);
            };
            const D2D1_RECT_F& hints = lay.hints_row;
            FillRect(dc, brStrokeDivider_.get(), card.left + 16.0f * scale_, hints.top, card.right - card.left - 32.0f * scale_, 1);
            if (IsHovered(vm, HitTestResult::SettingsToggle, 24)) {
                MakeBrush(dc, theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), hints.left + 4.0f * scale_, hints.top + 2.0f * scale_,
                                hints.right - hints.left - 8.0f * scale_, hints.bottom - hints.top - 4.0f * scale_, 4.0f * scale_);
            }
            const float sw_right = hints.right - 16.0f * scale_;
            tip_row(hints, L"\xE82F", pulse::l10n::Get(pulse::l10n::StringId::SettingsHints),
                    pulse::l10n::Get(pulse::l10n::StringId::SettingsHintsDesc), sw_right - switch_w - 12.0f * scale_);
            glass::ControlState st{};
            st.checked = vm.settings_show_hints;
            st.hovered = IsHovered(vm, HitTestResult::SettingsToggle, 24);
            controls.Switch(st, SettingsGlassControls::Group::Toggle, 24);
            const float mid = (hints.top + hints.bottom) * 0.5f;
            painter_.DrawSwitch(D2D1::RectF(sw_right - switch_w, mid - switch_h * 0.5f, sw_right, mid + switch_h * 0.5f), L"", st);
            const D2D1_RECT_F& reset = lay.hints_reset_row;
            {
                // The dependent row's band, clipped to the card's rounded corners.
                ComPtr<ID2D1Factory> factory; dc->GetFactory(&factory);
                ComPtr<ID2D1RoundedRectangleGeometry> clip;
                if (factory.get()) factory->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(D2D1::RectF(card.left + 1.0f, card.top + 1.0f, card.right - 1.0f, card.bottom - 1.0f),
                                      7.0f * scale_, 7.0f * scale_), &clip);
                if (clip.get()) dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clip.get()), nullptr);
                MakeBrush(dc, WithAlpha(theme.text, dark_ui ? 0.045f : 0.028f), brFillHover_);
                dc->FillRectangle(D2D1::RectF(card.left, reset.top, card.right, card.bottom), brFillHover_.get());
                if (clip.get()) dc->PopLayer();
            }
            MakeBrush(dc, WithAlpha(theme.text_secondary, 0.32f), brTextSecondary_);
            FillRoundedRect(dc, brTextSecondary_.get(), card.left + 29.0f * scale_, reset.top + 12.0f * scale_,
                            1.5f * scale_, reset.bottom - reset.top - 24.0f * scale_, 0.75f * scale_);
            tip_row(reset, L"\xE72C", pulse::l10n::Get(pulse::l10n::StringId::SettingsHintsReset),
                    pulse::l10n::Get(vm.settings_tips_seen ? pulse::l10n::StringId::SettingsHintsResetDesc
                                                           : pulse::l10n::StringId::HintsResetDone),
                    lay.hints_reset_button.left - 8.0f * scale_);
            glass::ControlState bs{};
            bs.enabled = vm.settings_tips_seen;
            bs.hovered = bs.enabled && IsHovered(vm, HitTestResult::SettingsToggle, 25);
            painter_.DrawButton({lay.hints_reset_button, pulse::l10n::Get(pulse::l10n::StringId::HintsResetButton), {},
                glass::ButtonKind::Standard, bs});
        }

        draw_card(lay.update_card);
        const bool upd_glass = lay.update_action[0].top < lay.update_card.top + 60.0f * scale_;
        const float ux = lay.update_card.left + (upd_glass ? 54.0f : 16.0f) * scale_;
        const float uw = (std::max)(0.0f, (upd_glass ? lay.update_action[0].left - 16.0f * scale_
                                                     : lay.update_card.right - 16.0f * scale_) - ux);
        if (upd_glass) {
            card_icon(lay.update_card, command_icons::Icon::Download);
            if (lay.update_auto_row.bottom > lay.update_auto_row.top)
                FillRect(dc, brStrokeDivider_.get(), lay.update_card.left + 20.0f * scale_, lay.update_auto_row.top,
                         lay.update_card.right - lay.update_card.left - 40.0f * scale_, 1);
        }
        MakeBrush(dc, theme.text, brText_);
        DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                     pulse::l10n::Get(pulse::l10n::StringId::Update),
                     ux, lay.update_card.top + (upd_glass ? 20.0f : 12.0f) * scale_, uw, 22.0f * scale_);
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                     vm.settings_version,
                     ux, lay.update_card.top + (upd_glass ? 44.0f : 40.0f) * scale_, uw, (upd_glass ? 20.0f : 22.0f) * scale_);
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                     vm.settings_update_status,
                     ux, lay.update_card.top + (upd_glass ? 64.0f : 66.0f) * scale_, uw, (upd_glass ? 20.0f : 38.0f) * scale_);
        glass::ControlState check{};
        check.enabled = vm.settings_update_enabled && !vm.settings_update_checking &&
            !vm.settings_update_downloading && !vm.settings_update_installing;
        check.hovered = check.enabled && IsHovered(vm, HitTestResult::SettingsUpdateAction, 0);
        painter_.DrawButton({lay.update_action[0],
            pulse::l10n::Get(pulse::l10n::StringId::CheckForUpdates), {},
            glass::ButtonKind::Standard, check});
        if (vm.settings_update_available) {
            glass::ControlState download{};
            download.enabled = !vm.settings_update_installing;
            download.hovered = IsHovered(vm, HitTestResult::SettingsUpdateAction, 1);
            painter_.DrawButton({lay.update_action[1],
                pulse::l10n::Get(vm.settings_update_downloading ? pulse::l10n::StringId::Cancel :
                    pulse::l10n::StringId::DownloadUpdate), {},
                glass::ButtonKind::Primary, download});
        }
        if (lay.update_auto_row.bottom > lay.update_auto_row.top) {
            // Same row as the diagnostics card's performance switch.
            const D2D1_RECT_F& row = lay.update_auto_row;
            const bool hovered = IsHovered(vm, HitTestResult::SettingsToggle, 31);
            if (hovered) {
                MakeBrush(dc, theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), row.left + 4.0f * scale_, row.top,
                                row.right - row.left - 8.0f * scale_, row.bottom - row.top,
                                4.0f * scale_);
            }
            const float ax = upd_glass ? 54.0f * scale_ : 16.0f * scale_;
            if (upd_glass)
                DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::Refresh)),
                    D2D1::RectF(row.left + 19.0f * scale_, row.top + 19.0f * scale_, row.left + 37.0f * scale_, row.top + 37.0f * scale_),
                    theme.text_secondary, theme.text_secondary);
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsAutoUpdate),
                         row.left + ax, row.top + 8.0f * scale_,
                         row.right - row.left - ax - 64.0f * scale_, 22.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::SettingsAutoUpdateDesc),
                         row.left + ax, row.top + 30.0f * scale_,
                         row.right - row.left - ax - 64.0f * scale_, 18.0f * scale_);
            glass::ControlState st{};
            st.checked = vm.settings_update_auto;
            st.hovered = hovered;
            controls.Switch(st, SettingsGlassControls::Group::Toggle, 31);
            painter_.DrawSwitch(D2D1::RectF(row.right - 16.0f * scale_ - switch_w,
                                            row.top + (56.0f * scale_ - switch_h) * 0.5f,
                                            row.right - 16.0f * scale_,
                                            row.top + (56.0f * scale_ + switch_h) * 0.5f),
                                L"", st);
        }
        if (!vm.settings_index_error.empty()) {
            MakeBrush(dc, theme.danger, brDanger_);
            DrawTextRect(dc, compositor_->SmallFormat(), brDanger_.get(),
                         vm.settings_index_error,
                         lay.content.left + pad, lay.update_card.bottom + 8.0f * scale_,
                         lay.content.right - lay.content.left - pad * 2, 36.0f * scale_);
        }

        draw_card(lay.release_card);
        {
            const D2D1_RECT_F& card = lay.release_card;
            const float x0 = card.left + (diag_glass ? 54.0f : 16.0f) * scale_;
            const float head_w = (std::max)(0.0f, lay.release_all.left - 12.0f * scale_ - x0);
            if (diag_glass)
                DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::History)),
                    D2D1::RectF(card.left + 19.0f * scale_, card.top + 14.0f * scale_, card.left + 37.0f * scale_, card.top + 32.0f * scale_),
                    theme.text_secondary, theme.text_secondary);
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::ReleaseNotes),
                         x0, card.top + 12.0f * scale_, head_w, 22.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::ReleaseNotesDesc),
                         x0, card.top + 38.0f * scale_, head_w, 22.0f * scale_);
            glass::ControlState all{};
            all.enabled = true;
            all.hovered = IsHovered(vm, HitTestResult::SettingsAboutAction, 2);
            painter_.DrawButton({lay.release_all, pulse::l10n::Get(pulse::l10n::StringId::ReleaseAll),
                                 {}, glass::ButtonKind::Standard, all});
            const auto* notes = vm.settings_release_notes;
            IDWriteTextFormat* small_fmt = compositor_->SmallFormat();
            const auto measure_small = [&](const std::wstring& t) {
                return MeasureTextWidth(compositor_->DwriteFactory(), small_fmt, t);
            };
            for (size_t i = 0; notes && i < notes->size() && i < lay.release_rows.size(); ++i) {
                const auto& note = (*notes)[i];
                const D2D1_RECT_F& row = lay.release_rows[i];
                const bool expanded = static_cast<int>(i) == vm.settings_release_expanded;
                if (VisibleInContent(row, lay.content)) {
                    if (IsHovered(vm, HitTestResult::SettingsReleaseNote, static_cast<int>(i))) {
                        MakeBrush(dc, theme.fill_hover, brFillHover_);
                        FillRoundedRect(dc, brFillHover_.get(), row.left, row.top,
                                        row.right - row.left, row.bottom - row.top, 4.0f * scale_);
                    }
                    painter_.DrawGlyph(expanded ? L"\uE70D" : L"\uE76C",
                                       D2D1::RectF(row.left + 6.0f * scale_, row.top,
                                                   row.left + 26.0f * scale_, row.bottom),
                                       theme.text_secondary);
                    const float vx = row.left + kReleaseTextInsetDip * scale_;
                    const std::wstring version_title = L"Pulse " + note.version;
                    const float title_w = MeasureTextWidth(compositor_->DwriteFactory(),
                                                           compositor_->TextFormat(), version_title);
                    MakeBrush(dc, theme.text, brText_);
                    DrawTextRect(dc, compositor_->TextFormat(), brText_.get(), version_title,
                                 vx, row.top + 7.0f * scale_, title_w + 4.0f * scale_, 22.0f * scale_);
                    float after = vx + title_w + 12.0f * scale_;
                    if (note.current) {
                        const std::wstring badge = pulse::l10n::Get(pulse::l10n::StringId::ReleaseCurrent);
                        const float bw = painter_.MeasureBadgeWidth(badge);
                        glass::BadgeSpec spec{};
                        spec.bounds = D2D1::RectF(after, row.top + 8.0f * scale_, after + bw,
                                                  row.top + 28.0f * scale_);
                        spec.text = badge;
                        spec.kind = glass::BadgeKind::Accent;
                        painter_.DrawBadge(spec);
                        after += bw + 12.0f * scale_;
                    }
                    const float preview_w = row.right - 12.0f * scale_ - after;
                    if (!expanded && !note.lines.empty() && preview_w > 60.0f * scale_) {
                        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
                        DrawTextRect(dc, small_fmt, brTextSecondary_.get(),
                                     FitEndEllipsis(note.lines.front(), preview_w, measure_small),
                                     after, row.top + 8.0f * scale_, preview_w, 20.0f * scale_);
                    }
                }
                if (!expanded || lay.release_body.bottom <= lay.release_body.top) continue;
                const D2D1_RECT_F& body = lay.release_body;
                const float text_x = body.left + kReleaseTextInsetDip * scale_;
                const float text_w = ReleaseTextWidth(body.right - body.left, scale_);
                float ly = body.top + 4.0f * scale_;
                MakeBrush(dc, theme.accent, brAccent_);
                const ReleaseTagSummary tags = SummarizeReleaseTags(note);
                const float tag_col = ReleaseTagColumn(&painter_, note, scale_);
                const float badge_h = kReleaseBadgeHeightDip * scale_;
                const auto draw_badge = [&](ReleaseTag tag, const std::wstring& label, float x, float y) {
                    const float bw = painter_.MeasureBadgeWidth(label);
                    glass::BadgeSpec spec{};
                    spec.bounds = D2D1::RectF(x, y, x + bw, y + badge_h);
                    spec.text = label;
                    StyleReleaseBadge(spec, tag, dark_ui);
                    painter_.DrawBadge(spec);
                    return bw;
                };
                for (size_t k = 0; k < note.lines.size(); ++k) {
                    if (ly > lay.content.bottom) break;
                    const ReleaseLineBox box = MeasureReleaseLine(&painter_, note, k, text_w, tag_col, tags, scale_);
                    const float h = box.Total();
                    if (ly + h >= lay.content.top) {
                        const float ty = ly + box.gap_above;
                        if (ReleaseLineHeading(note, k)) {
                            painter_.DrawWrappedSection(note.lines[k], D2D1::Point2F(text_x, ty), text_w,
                                                        theme.text);
                        } else if (tag_col > 0.0f && ReleaseLineTagged(note, k)) {
                            // Tag in a column of its own; the item wraps beside it.
                            draw_badge(note.tags[k], note.tag_labels[k], text_x, ty + 1.0f * scale_);
                            painter_.DrawWrappedCaption(note.lines[k], D2D1::Point2F(text_x + tag_col, ty),
                                                        (std::max)(40.0f * scale_, text_w - tag_col), theme.text);
                        } else {
                            if (k < note.bullets.size() && note.bullets[k]) {
                                const float r = 2.5f * scale_;
                                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(text_x - 12.0f * scale_,
                                                                            ty + 9.0f * scale_), r, r),
                                                brAccent_.get());
                            }
                            painter_.DrawWrappedCaption(note.lines[k], D2D1::Point2F(text_x, ty), text_w,
                                                        theme.text);
                        }
                        if (box.legend_h > 0.0f) {
                            // Under the summary: 新功能 10 · 新设置 8 · 改进 19 · 修复 8.
                            float lx = text_x;
                            const float legend_y = ty + box.text_h + 6.0f * scale_;
                            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
                            for (int t = 1; t < kReleaseTagCount; ++t) {
                                if (!tags.count[t] || !tags.label[t]) continue;
                                lx += draw_badge(static_cast<ReleaseTag>(t), *tags.label[t], lx, legend_y) +
                                      5.0f * scale_;
                                const std::wstring count = std::to_wstring(tags.count[t]);
                                const float count_w = measure_small(count);
                                DrawTextRect(dc, small_fmt, brTextSecondary_.get(), count, lx,
                                             legend_y - 1.0f * scale_, count_w + 4.0f * scale_, badge_h);
                                lx += count_w + 16.0f * scale_;
                            }
                        }
                    }
                    ly += h + kReleaseLineGapDip * scale_;
                }
            }
        }
    } else if (vm.settings_page == 5 || vm.settings_page == 8) {
        DrawSettingsPacks(vm, rect, theme);
    } else if (vm.settings_page == 6) {
        DrawSettingsSysCtx(vm, rect, theme);
    } else if (vm.settings_page == 7) {
        DrawSettingsShortcuts(vm, rect, theme);
    } else if (vm.settings_page == kSettingsPageAi) {
        DrawSettingsAi(vm, rect, theme);
    } else if (vm.settings_page == kSettingsPageAssistant) {
        DrawSettingsAssistant(vm, rect, theme);
    } else if (vm.settings_page == 4) {
        const bool split_options = lay.dup_min_size[0].left > lay.dup_scope[2].right;
        if (split_options) {
            const float P = 20.0f * scale_;
            const bool dk = ThemeIsDark(theme);
            const auto& opts = lay.duplicate_options;
            const D2D1_RECT_F lcard = D2D1::RectF(opts.left, opts.top, lay.dup_scope[2].right + P, opts.bottom);
            const D2D1_RECT_F rcard = D2D1::RectF(lay.dup_min_size[0].left - P, opts.top, opts.right, opts.bottom);
            draw_card(lcard);
            draw_card(rcard);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), vm.dup_hint,
                         lay.content.left + pad, origin + pad + 44.0f * scale_,
                         lay.content.right - lay.content.left - pad * 2, 28.0f * scale_);
            // Card headers: a 16 px line icon, the title, then (size card) its caption.
            const auto header = [&](const D2D1_RECT_F& card, command_icons::Icon icon, l10n::StringId title) {
                const float hx = card.left + P, hy = card.top + P;
                DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(icon)),
                    D2D1::RectF(hx, hy + 3.0f * scale_, hx + 16.0f * scale_, hy + 19.0f * scale_),
                    theme.text_secondary, theme.text_secondary);
                painter_.DrawText(l10n::Get(title), D2D1::RectF(hx + 26.0f * scale_, hy, card.right - P, hy + 22.0f * scale_),
                    compositor_->TextFormat(), theme.text);
            };
            header(lcard, command_icons::Icon::Folder, l10n::StringId::Location);
            header(rcard, command_icons::Icon::FolderSize, l10n::StringId::DupMinSize);
            painter_.DrawWrappedCaption(l10n::Get(l10n::StringId::DupWhereDesc),
                {lcard.left + P + 26.0f * scale_, lcard.top + P + 26.0f * scale_},
                lcard.right - lcard.left - 2 * P - 26.0f * scale_, theme.text_secondary);
            painter_.DrawWrappedCaption(l10n::Get(l10n::StringId::DupMinSizeDesc),
                {rcard.left + P + 26.0f * scale_, rcard.top + P + 26.0f * scale_},
                rcard.right - rcard.left - 2 * P - 26.0f * scale_, theme.text_secondary);
            static constexpr pulse::l10n::StringId kScopeG[] = {
                pulse::l10n::StringId::DupScopeFolder, pulse::l10n::StringId::DupScopeDrive, pulse::l10n::StringId::DupScopeAll};
            static constexpr pulse::l10n::StringId kMinG[] = {
                pulse::l10n::StringId::DupMinSize1KB, pulse::l10n::StringId::DupMinSize1MB, pulse::l10n::StringId::DupMinSize10MB};
            const auto segmented = [&](const D2D1_RECT_F* cells, const pulse::l10n::StringId* names, int value, HitTestResult::Region region) {
                if (NativeSegments(glass_style_, cells, 3, value,
                                   [&](int i) { return SegmentItem{std::wstring(l10n::Get(names[i]))}; }, !vm.dup_scanning))
                    return;
                for (int i = 0; i < 3; ++i) {
                    if (!vm.dup_scanning && i != value && IsHovered(vm, region, i))
                        glass_style_.Draw(GlassPart::Hover, cells[i]);
                    painter_.DrawText(l10n::Get(names[i]), cells[i], compositor_->TextFormat(),
                        vm.dup_scanning ? theme.text_disabled : i == value ? theme.text : theme.text_secondary,
                        glass::HorizontalAlignment::Center);
                }
            };
            segmented(lay.dup_scope, kScopeG, vm.dup_scope, HitTestResult::SettingsDupScope);
            segmented(lay.dup_min_size, kMinG, vm.dup_min_size, HitTestResult::SettingsDupMinSize);
            const float row = lay.dup_scan.top;
            if (vm.dup_scope == 0) {
                // The folder as a glass field: icon, path (or the prompt), Browse inside its right end.
                const D2D1_RECT_F field = D2D1::RectF(lay.dup_scope[0].left, row, lay.dup_scope[2].right, row + 40.0f * scale_);
                if (!glass_style_.Widget(GlassWidget::Field, field, {.enabled = !vm.dup_scanning}, theme.accent)) {
                    painter_.FillRoundedRect(field, 20.0f * scale_, theme.fill_input);
                    painter_.StrokeRoundedRect(field, 20.0f * scale_, theme.stroke_card);
                }
                DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::Folder)),
                    D2D1::RectF(field.left + 14.0f * scale_, row + 12.0f * scale_, field.left + 30.0f * scale_, row + 28.0f * scale_),
                    theme.text_secondary, theme.text_secondary);
                const bool chosen = !vm.dup_folder.empty();
                MakeBrush(dc, chosen ? theme.text : theme.text_secondary, brText_);
                DrawTextRect(dc, compositor_->SmallFormat(), brText_.get(),
                    chosen ? vm.dup_folder : pulse::l10n::Get(pulse::l10n::StringId::DupFolderPlaceholder),
                    field.left + 40.0f * scale_, row + 4.0f * scale_,
                    (std::max)(0.0f, lay.dup_browse.left - field.left - 50.0f * scale_), 32.0f * scale_);
                glass::ControlState browse{};
                browse.enabled = !vm.dup_scanning;
                browse.hovered = browse.enabled && IsHovered(vm, HitTestResult::SettingsDupBrowse);
                painter_.DrawButton({lay.dup_browse, pulse::l10n::Get(pulse::l10n::StringId::DupBrowse), {},
                    glass::ButtonKind::Standard, browse});
            } else if (vm.dup_scope == 1) {
                for (size_t i = 0; i < vm.dup_drives.size() && i < lay.dup_drives.size(); ++i) {
                    glass::ControlState chip{};
                    chip.checked = vm.dup_drives[i].selected;
                    chip.selected = vm.dup_drives[i].selected;
                    chip.enabled = !vm.dup_scanning;
                    chip.hovered = chip.enabled && IsHovered(vm, HitTestResult::SettingsDupDrive, static_cast<int>(i));
                    painter_.DrawButton({lay.dup_drives[i], vm.dup_drives[i].label, {}, glass::ButtonKind::Toggle, chip});
                }
            } else {
                // All local disks: say what that covers, on the field's line.
                DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::Drive)),
                    D2D1::RectF(lay.dup_scope[0].left + 2.0f * scale_, row + 12.0f * scale_,
                                lay.dup_scope[0].left + 18.0f * scale_, row + 28.0f * scale_),
                    theme.text_secondary, theme.text_secondary);
                MakeBrush(dc, theme.text_secondary, brTextSecondary_);
                DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), vm.dup_hint,
                    lay.dup_scope[0].left + 28.0f * scale_, row + 4.0f * scale_,
                    lay.dup_scope[2].right - lay.dup_scope[0].left - 28.0f * scale_, 32.0f * scale_);
            }
            glass::ControlState scan{};
            scan.enabled = vm.dup_can_scan && !vm.dup_scanning;
            scan.hovered = scan.enabled && IsHovered(vm, HitTestResult::SettingsDupScan);
            painter_.DrawButton({lay.dup_scan, pulse::l10n::Get(pulse::l10n::StringId::DupScan), {},
                glass::ButtonKind::Primary, scan});
            if (vm.dup_scanning) {
                glass::ControlState cancel{};
                cancel.enabled = true;
                cancel.hovered = IsHovered(vm, HitTestResult::SettingsDupCancel);
                painter_.DrawButton({lay.dup_cancel, pulse::l10n::Get(pulse::l10n::StringId::Cancel), {},
                    glass::ButtonKind::Standard, cancel});
            }
            // Nothing scanned yet: a quiet empty state with the three checks a
            // match passes, instead of a bare page.
            const float area_top = opts.bottom + 28.0f * scale_;
            const float area_bottom = lay.content.bottom - 28.0f * scale_;
            if (!vm.dup_scanning && !vm.dup_show_progress && vm.dup_empty.empty() && vm.dup_groups.empty() &&
                area_bottom - area_top >= 190.0f * scale_) {
                const float block_h = 186.0f * scale_;
                const float by = area_top + (std::max)(0.0f, (area_bottom - area_top - block_h) * 0.36f);
                const float cx = std::round((opts.left + opts.right) * 0.5f);
                const float rr = 36.0f * scale_;
                const float ccy = by + rr;
                MakeBrush(dc, WithAlpha(theme.accent, dk ? 0.20f : 0.12f), brFillHover_);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, ccy), rr, rr), brFillHover_.get());
                MakeBrush(dc, WithAlpha(theme.accent, dk ? 0.34f : 0.22f), brAccent_);
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, ccy), rr - 0.5f * scale_, rr - 0.5f * scale_), brAccent_.get(), 1.0f * scale_);
                const D2D1_COLOR_F ink = dk ? WithAlpha(theme.text, 0.92f) : theme.accent;
                DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::Compare)),
                    D2D1::RectF(cx - 15.0f * scale_, ccy - 15.0f * scale_, cx + 15.0f * scale_, ccy + 15.0f * scale_), ink, ink);
                const float ty = by + 2.0f * rr + 16.0f * scale_;
                painter_.DrawText(l10n::Get(l10n::StringId::ActFindDuplicates),
                    D2D1::RectF(opts.left, ty, opts.right, ty + 24.0f * scale_), compositor_->TextFormat(), theme.text,
                    glass::HorizontalAlignment::Center);
                painter_.DrawText(l10n::Get(l10n::StringId::DupEmptyDesc),
                    D2D1::RectF(opts.left, ty + 26.0f * scale_, opts.right, ty + 46.0f * scale_), compositor_->SmallFormat(),
                    theme.text_secondary, glass::HorizontalAlignment::Center);
                static constexpr l10n::StringId kSteps[] = {l10n::StringId::DupFS1, l10n::StringId::DupFS2, l10n::StringId::DupFS3};
                float w[3]{}, total = 0.0f;
                const float chev = 22.0f * scale_;
                for (int k = 0; k < 3; ++k) {
                    w[k] = std::ceil(typography::MeasureLine(compositor_, compositor_->SmallFormat(), l10n::Get(kSteps[k]))) + 28.0f * scale_;
                    total += w[k];
                }
                total += 2.0f * chev;
                float sx = std::round(cx - total * 0.5f);
                const float sy = ty + 46.0f * scale_ + 16.0f * scale_;
                for (int k = 0; k < 3; ++k) {
                    const D2D1_RECT_F chip = D2D1::RectF(sx, sy, sx + w[k], sy + 30.0f * scale_);
                    // A frosted pill: white veil and a bright rim (glass), a quiet plate otherwise.
                    painter_.FillRoundedRect(chip, 15.0f * scale_,
                        painter_.GlassWorkspace() ? D2D1::ColorF(1, 1, 1, dk ? 0.07f : 0.46f) : theme.fill_input);
                    painter_.StrokeRoundedRect(chip, 15.0f * scale_,
                        painter_.GlassWorkspace() ? D2D1::ColorF(1, 1, 1, dk ? 0.14f : 0.80f) : theme.stroke_card);
                    painter_.DrawText(l10n::Get(kSteps[k]), chip, compositor_->SmallFormat(), theme.text_secondary,
                        glass::HorizontalAlignment::Center);
                    sx += w[k];
                    if (k < 2) {
                        DrawUilIcon(static_cast<wchar_t>(0x100 + static_cast<int>(command_icons::Icon::ChevronRight)),
                            D2D1::RectF(sx + 5.0f * scale_, sy + 9.0f * scale_, sx + 17.0f * scale_, sy + 21.0f * scale_),
                            WithAlpha(theme.text_secondary, 0.7f), WithAlpha(theme.text_secondary, 0.7f));
                        sx += chev;
                    }
                }
            }
        } else {
        if (split_options) {
            const float bottom = lay.dup_scan.top - 14*scale_;
            const auto& opts = lay.duplicate_options;
            draw_card(D2D1::RectF(opts.left, opts.top, lay.dup_scope[2].right+16*scale_, bottom));
            draw_card(D2D1::RectF(lay.dup_min_size[0].left-16*scale_, opts.top, opts.right, bottom));
        } else draw_card(lay.duplicate_options);
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), vm.dup_hint,
                     lay.content.left + pad, origin + pad + 44.0f * scale_,
                     lay.content.right - lay.content.left - pad * 2, 28.0f * scale_);
        static constexpr pulse::l10n::StringId kScope[] = {
            pulse::l10n::StringId::DupScopeFolder,
            pulse::l10n::StringId::DupScopeDrive,
            pulse::l10n::StringId::DupScopeAll,
        };
        if (split_options) {
            const auto& cells = lay.dup_scope;
            const bool native = NativeSegments(glass_style_, &cells[0], 3, vm.dup_scope,
                [&](int i) { return SegmentItem{std::wstring(l10n::Get(kScope[i]))}; }, !vm.dup_scanning);
            for (int i = 0; i < 3 && !native; ++i) {
                if (!vm.dup_scanning && i != vm.dup_scope && IsHovered(vm,HitTestResult::SettingsDupScope,i))
                    glass_style_.Draw(GlassPart::Hover,cells[i]);
                painter_.DrawText(l10n::Get(kScope[i]),cells[i],compositor_->TextFormat(),
                    vm.dup_scanning ? theme.text_disabled : i == vm.dup_scope ? theme.text : theme.text_secondary,
                    glass::HorizontalAlignment::Center);
            }
        } else if (!NativeSegments(glass_style_, &lay.dup_scope[0], 3, vm.dup_scope,
                       [&](int i) { return SegmentItem{std::wstring(pulse::l10n::Get(kScope[i]))}; }, !vm.dup_scanning)) {
            painter_.DrawSegmentedTrack(D2D1::RectF(lay.dup_scope[0].left, lay.dup_scope[0].top, lay.dup_scope[2].right, lay.dup_scope[2].bottom));
            if (vm.dup_scope >= 0 && vm.dup_scope < 3) DrawSettingsSegmentPlate(120001, vm.dup_scope, lay.dup_scope[vm.dup_scope], !vm.dup_scanning);
            for (int i = 0; i < 3; ++i) {
                glass::SegmentedItemSpec segment;
                segment.bounds = lay.dup_scope[i];
                segment.shared_track = true;
                segment.text = pulse::l10n::Get(kScope[i]);
                segment.position = i == 0 ? glass::SegmentPosition::First
                                 : i == 2 ? glass::SegmentPosition::Last
                                          : glass::SegmentPosition::Middle;
                segment.state.selected = vm.dup_scope == i;
                segment.suppress_plate = segment.state.selected;
                segment.state.enabled = !vm.dup_scanning;
                segment.state.hovered = segment.state.enabled &&
                    IsHovered(vm, HitTestResult::SettingsDupScope, i);
                painter_.DrawSegmentedItem(segment);
            }
        }
        if (vm.dup_scope == 0) {
            MakeBrush(dc, theme.text, brText_);
            const std::wstring folder = vm.dup_folder.empty()
                ? pulse::l10n::Get(pulse::l10n::StringId::DupFolderPlaceholder)
                : vm.dup_folder;
            DrawTextRect(dc, compositor_->SmallFormat(), brText_.get(), folder,
                         lay.content.left + pad + 16.0f * scale_, lay.dup_browse.top,
                         lay.dup_browse.left - lay.content.left - pad - 28.0f * scale_,
                         32.0f * scale_);
            glass::ControlState browse{};
            browse.enabled = !vm.dup_scanning;
            browse.hovered = browse.enabled && IsHovered(vm, HitTestResult::SettingsDupBrowse);
            painter_.DrawButton({lay.dup_browse,
                pulse::l10n::Get(pulse::l10n::StringId::DupBrowse), {},
                glass::ButtonKind::Standard, browse});
        } else if (vm.dup_scope == 1) {
            for (size_t i = 0; i < vm.dup_drives.size() && i < lay.dup_drives.size(); ++i) {
                glass::ControlState chip{};
                chip.checked = vm.dup_drives[i].selected;
                chip.selected = vm.dup_drives[i].selected;
                chip.enabled = !vm.dup_scanning;
                chip.hovered = chip.enabled &&
                    IsHovered(vm, HitTestResult::SettingsDupDrive, static_cast<int>(i));
                painter_.DrawButton({lay.dup_drives[i], vm.dup_drives[i].label, {},
                    glass::ButtonKind::Toggle, chip});
            }
        }
        static constexpr pulse::l10n::StringId kMin[] = {
            pulse::l10n::StringId::DupMinSize1KB,
            pulse::l10n::StringId::DupMinSize1MB,
            pulse::l10n::StringId::DupMinSize10MB,
        };
        if (split_options) {
            const auto& r = lay.dup_min_size[0];
            const float top = lay.duplicate_options.top + 13*scale_;
            painter_.DrawText(l10n::Get(l10n::StringId::DupMinSize),
                D2D1::RectF(r.left,top,lay.dup_min_size[2].right,top+21*scale_),compositor_->TextFormat(),theme.text);
            painter_.DrawWrappedCaption(l10n::Get(l10n::StringId::DupMinSizeDesc),
                {r.left,top+23*scale_},lay.dup_min_size[2].right-r.left,theme.text_secondary);
        } else {
            const float label_top = lay.dup_min_size[0].top - 40.0f * scale_;
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::DupMinSize),
                         lay.content.left + pad + 16*scale_, label_top,
                         lay.content.right - lay.content.left - pad * 2, 20.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(),
                         pulse::l10n::Get(pulse::l10n::StringId::DupMinSizeDesc),
                         lay.content.left + pad + 16*scale_, label_top + 20.0f * scale_,
                         lay.content.right - lay.content.left - pad * 2, 18.0f * scale_);
        }
        if (split_options) {
            const auto& cells = lay.dup_min_size;
            const bool native = NativeSegments(glass_style_, &cells[0], 3, vm.dup_min_size,
                [&](int i) { return SegmentItem{std::wstring(l10n::Get(kMin[i]))}; }, !vm.dup_scanning);
            for (int i = 0; i < 3 && !native; ++i) {
                if (!vm.dup_scanning && i != vm.dup_min_size && IsHovered(vm,HitTestResult::SettingsDupMinSize,i))
                    glass_style_.Draw(GlassPart::Hover,cells[i]);
                painter_.DrawText(l10n::Get(kMin[i]),cells[i],compositor_->TextFormat(),
                    vm.dup_scanning ? theme.text_disabled : i == vm.dup_min_size ? theme.text : theme.text_secondary,
                    glass::HorizontalAlignment::Center);
            }
        } else if (!NativeSegments(glass_style_, &lay.dup_min_size[0], 3, vm.dup_min_size,
                       [&](int i) { return SegmentItem{std::wstring(pulse::l10n::Get(kMin[i]))}; }, !vm.dup_scanning)) {
            painter_.DrawSegmentedTrack(D2D1::RectF(lay.dup_min_size[0].left, lay.dup_min_size[0].top, lay.dup_min_size[2].right, lay.dup_min_size[2].bottom));
            if (vm.dup_min_size >= 0 && vm.dup_min_size < 3) DrawSettingsSegmentPlate(120002, vm.dup_min_size, lay.dup_min_size[vm.dup_min_size], !vm.dup_scanning);
            for (int i = 0; i < 3; ++i) {
                glass::SegmentedItemSpec segment;
                segment.bounds = lay.dup_min_size[i];
                segment.shared_track = true;
                segment.text = pulse::l10n::Get(kMin[i]);
                segment.position = i == 0 ? glass::SegmentPosition::First
                                 : i == 2 ? glass::SegmentPosition::Last
                                          : glass::SegmentPosition::Middle;
                segment.state.selected = vm.dup_min_size == i;
                segment.suppress_plate = segment.state.selected;
                segment.state.enabled = !vm.dup_scanning;
                segment.state.hovered = segment.state.enabled &&
                    IsHovered(vm, HitTestResult::SettingsDupMinSize, i);
                painter_.DrawSegmentedItem(segment);
            }
        }
        glass::ControlState scan{};
        scan.enabled = vm.dup_can_scan && !vm.dup_scanning;
        scan.hovered = scan.enabled && IsHovered(vm, HitTestResult::SettingsDupScan);
        painter_.DrawButton({lay.dup_scan, pulse::l10n::Get(pulse::l10n::StringId::DupScan), {},
            glass::ButtonKind::Primary, scan});
        glass::ControlState cancel{};
        cancel.enabled = vm.dup_scanning;
        cancel.hovered = cancel.enabled && IsHovered(vm, HitTestResult::SettingsDupCancel);
        painter_.DrawButton({lay.dup_cancel, pulse::l10n::Get(pulse::l10n::StringId::Cancel), {},
            glass::ButtonKind::Standard, cancel});
        }
        if (vm.dup_show_progress) {
            draw_card(lay.dup_progress);
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->SmallFormat(), brText_.get(), vm.dup_status,
                         lay.dup_progress.left + 16.0f * scale_, lay.dup_progress.top + 10.0f * scale_,
                         lay.dup_progress.right - lay.dup_progress.left - 32.0f * scale_,
                         18.0f * scale_);
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), vm.dup_speed,
                         lay.dup_progress.left + 16.0f * scale_, lay.dup_progress.top + 28.0f * scale_,
                         lay.dup_progress.right - lay.dup_progress.left - 32.0f * scale_,
                         16.0f * scale_);
            glass::ProgressSpec bar;
            bar.bounds = D2D1::RectF(lay.dup_progress.left + 16.0f * scale_,
                                     lay.dup_progress.bottom - 18.0f * scale_,
                                     lay.dup_progress.right - 16.0f * scale_,
                                     lay.dup_progress.bottom - 10.0f * scale_);
            bar.indeterminate = vm.dup_progress_indeterminate;
            bar.value = vm.dup_progress_value;
            bar.animation_progress = vm.dup_animation;
            painter_.DrawProgressBar(bar);
        }
        if (!vm.dup_empty.empty()) {
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), vm.dup_empty,
                         lay.content.left + pad, lay.dup_progress.bottom > lay.dup_progress.top
                             ? lay.dup_progress.bottom + 8.0f * scale_
                             : lay.dup_scan.bottom + 12.0f * scale_,
                         lay.content.right - lay.content.left - pad * 2, 28.0f * scale_);
        }
        for (size_t g = 0; g < vm.dup_groups.size() && g < lay.dup_group_cards.size(); ++g) {
            const auto& card = lay.dup_group_cards[g];
            if (!VisibleInContent(card, lay.content)) continue;
            draw_card(card);
            MakeBrush(dc, theme.text, brText_);
            DrawTextRect(dc, compositor_->TextFormat(), brText_.get(), vm.dup_groups[g].title,
                         card.left + 16.0f * scale_, card.top + 12.0f * scale_,
                         card.right - card.left - 32.0f * scale_, 24.0f * scale_);
            const float file_h = 32.0f * scale_;
            const float inner = 16.0f * scale_;
            float fy = card.top + 48.0f * scale_;
            for (size_t f = 0; f < vm.dup_groups[g].files.size(); ++f) {
                if (fy + file_h <= lay.content.top) {
                    fy += file_h;
                    continue;
                }
                if (fy >= lay.content.bottom) break;
                const auto& file = vm.dup_groups[g].files[f];
                const D2D1_RECT_F keep_rc = D2D1::RectF(card.left + inner, fy,
                    card.left + inner + 88.0f * scale_, fy + file_h);
                const D2D1_RECT_F open_rc = D2D1::RectF(card.left + inner + 92.0f * scale_, fy,
                    card.right - inner, fy + file_h);
                glass::ControlState radio{};
                radio.checked = file.keep;
                radio.enabled = !vm.dup_scanning;
                radio.hovered = radio.enabled &&
                    IsHovered(vm, HitTestResult::SettingsDupKeep, static_cast<int>(g),
                              static_cast<int>(f));
                painter_.DrawRadioButton(keep_rc,
                    pulse::l10n::Get(pulse::l10n::StringId::DupKeep), radio);
                MakeBrush(dc, theme.text, brText_);
                DrawTextRect(dc, compositor_->SmallFormat(), brText_.get(), file.name,
                             open_rc.left, open_rc.top, open_rc.right - open_rc.left,
                             16.0f * scale_);
                MakeBrush(dc, theme.text_secondary, brTextSecondary_);
                DrawTextRect(dc, compositor_->SmallFormat(), brTextSecondary_.get(), file.detail,
                             open_rc.left, open_rc.top + 14.0f * scale_,
                             open_rc.right - open_rc.left, 14.0f * scale_);
                fy += file_h;
            }
            if (g < lay.dup_group_delete.size() &&
                VisibleInContent(lay.dup_group_delete[g], lay.content)) {
                glass::ControlState del{};
                del.enabled = !vm.dup_scanning;
                del.hovered = del.enabled &&
                    IsHovered(vm, HitTestResult::SettingsDupGroupDelete, static_cast<int>(g));
                painter_.DrawButton({lay.dup_group_delete[g],
                    pulse::l10n::Get(pulse::l10n::StringId::DupDeleteExtras), {},
                    glass::ButtonKind::Standard, del});
            }
        }
        if (vm.dup_show_delete_all) {
            glass::ControlState all{};
            all.enabled = !vm.dup_scanning;
            all.hovered = all.enabled && IsHovered(vm, HitTestResult::SettingsDupDeleteAll);
            painter_.DrawButton({lay.dup_delete_all, vm.dup_delete_all, {},
                glass::ButtonKind::Primary, all});
        }
    }
    dc->PopAxisAlignedClip();

    const float view = lay.content.bottom - lay.content.top;
    if (lay.content_h > view + 1.0f) {
        glass::ScrollbarSpec bar = SettingsScrollbar(lay, scale_, vm);
        bar.offset = vm.settings_scroll;
        painter_.DrawScrollbar(bar);
    }
    if (floating_search) {
        content_clip.Pop();
        theme = nav_theme;
        if (glass_mode) {
            active_nav_band = -1;
            ApplyZoneSurface(theme, true, nav_veil);
        }
        draw_search();
    }
}

D2D1_RECT_F MainRenderer::NativeSettingsRect(float window_w, float window_h, const WindowViewModel& vm) const {
    if (vm.settings_page != kSettingsPageNativeExtensions || !vm.settings_search_query.empty()) return {};
    return MakeSettingsLayout(vm, D2D1::RectF(0, 0, window_w, window_h), scale_,
        title_bar_height_, status_height_, &painter_).native_settings_content;
}
float MainRenderer::NativeSettingsHeaderScrollMax(float window_w, float window_h, const WindowViewModel& vm) const {
    if (vm.settings_page != kSettingsPageNativeExtensions || !vm.settings_search_query.empty()) return 0.0f;
    return MakeSettingsLayout(vm, D2D1::RectF(0, 0, window_w, window_h), scale_,
        title_bar_height_, status_height_, &painter_).native_header_scroll_max;
}

D2D1_RECT_F MainRenderer::SettingsDropdownBounds(const WindowViewModel& vm, int index, float window_w, float window_h) const {
    const auto l=MakeSettingsLayout(vm,D2D1::RectF(0,0,window_w,window_h),scale_,title_bar_height_,status_height_,&painter_);
    if(index==13) return l.double_click_interval_choice;
    if(index==14) return l.theme_pack_choice;
    if(index==15) return l.icon_theme_choice;
    if(index==kSettingsDropdownOpenWithMru) return l.context_open_with_mru_choice;
    if(index>=10 && index<=12) return l.integration_choice[index-10];
    if(index==3) return l.assistant.model_choice;
    if(index==4) return l.assistant.voice_service;
    if(index==5) return l.assistant.voice_model;
    if(index==6) return l.assistant.voice_mic;
    return index==0 ? l.effect_choice : index==2 ? l.pack_dl_choice : l.language_choice;
}

bool MainRenderer::SettingsAssistantField(AsstField which, D2D1_RECT_F& field, D2D1_RECT_F& clip) const {
    const D2D1_RECT_F& r=asst_fields_[static_cast<int>(which)];
    if(!asst_drawn_ || r.right<=r.left) return false;
    field=r;
    clip=asst_clip_;
    return true;
}

void MainRenderer::SettingsAssistantEditColors(D2D1_COLOR_F& back, D2D1_COLOR_F& fore, D2D1_COLOR_F& hint) const {
    back=asst_edit_back_;
    fore=asst_edit_fore_;
    hint=asst_edit_hint_;
}

float MainRenderer::SettingsDestinationOffset(const WindowViewModel& vm, int setting_id, float window_w, float window_h) const {
    const auto l=MakeSettingsLayout(vm,D2D1::RectF(0,0,window_w,window_h),scale_,title_bar_height_,status_height_,&painter_);
    using I=l10n::StringId;
    D2D1_RECT_F target{};
    switch(static_cast<I>(setting_id)) {
    case I::SettingsTheme: target=l.theme_row;break;
    case I::SettingsThemeColor: target=l.accent_card;break;
    case I::SettingsWindowEffect: target=l.effect_card;break;
    case I::MenuAcrylic: target=l.menu_acrylic_row;break;
    case I::SettingsLanguage: target=l.language_card;break;
    case I::StartupDialogsTitle:
    case I::ThirdPartyDialogsExperimental: target=l.dialog_management_section;break;
    case I::SettingsSecStartupTray: target=l.section[2];break;
    case I::SettingsIntegration: target=l.integration_section;break;
    case I::SettingsDefaultManager: target=l.default_manager_row;break;
    case I::SettingsLaunch: target=l.startup_row[0];break;
    case I::SettingsStartInTray: target=l.start_in_tray_row;break;
    case I::SettingsKeepRunning: target=l.startup_row[1];break;
    case I::SettingsNotifyIcon: target=l.notify_icon_card;break;
    case I::SettingsHomeFolder: target=l.home_folder_card;break;
    case I::SettingsStartupOpen: target=l.startup_open_card;break;
    case I::SettingsTabActiveStyle: target=l.tab_active_style_card;break;
    case I::SettingsTabLayout: target=l.tab_layout_card;break;
    case I::SettingsTabRows: target=l.tab_rows_card;break;
    case I::SettingsNewTabOpen: target=l.new_tab_open_card;break;
    case I::SettingsOpenPulseIcon: target=l.open_pulse_icon_card;break;
    case I::SettingsNewWindowShows: target=l.new_window_shows_card;break;
    case I::SettingsArrangeMinimized: target=l.arrange_minimized_row;break;
    case I::SettingsArrangeGap: target=l.arrange_gap_card;break;
    case I::SettingsExternalOpen: target=l.external_open_card;break;
    case I::SettingsCloseLastTab: target=l.close_last_tab_row;break;
    case I::SettingsCloseTabDoubleClick: target=l.close_tab_double_click_row;break;
    case I::SettingsSidebarNewTab: target=l.sidebar_new_tab_row;break;
    case I::SettingsDimInactivePanes: target=l.dim_inactive_panes_row;break;
    case I::SettingsContextLargeIcons: target=l.context_icon_style_row;break;
    case I::SettingsOpenWithMru: target=l.context_open_with_mru_row;break;
    case I::SettingsConfirmDelete: target=l.confirm_delete_row;break;
    case I::SettingsOpenFolders: target=l.integration_cover[0];break;
    case I::SettingsRowHeight: target=l.density_card;break;
    case I::SettingsShowPerformance: target=l.diagnostics_perf;break;
    case I::AccentCustomTitle: target=l.accent_custom_head;break;
    case I::ListSmartDate: target=l.list_style_row[0];break;
    case I::ListZebraRows: target=l.list_style_row[1];break;
    case I::ListSizeBar: target=l.list_style_row[2];break;
        case I::ListTagNameColor: target=l.list_style_row[3];break;
    case I::ListSelectionOutline: target=l.list_style_row[4];break;
    case I::ListThumbnailBadges: target=l.list_style_row[5];break;
    case I::MediaColumnsTitle: target=l.list_style_row[6];break;
    case I::FolderCardStyle: target=l.list_style_row[7];break;
    case I::FolderCardLook: target=l.folder_look_row;break;
    case I::FolderCardPhotos: target=l.list_style_row[8];break;
    case I::FolderCardGlass: target=l.folder_glass_card;break;
    case I::FolderCardTags: target=l.list_style_row[9];break;
    case I::FolderCardFan: target=l.list_style_row[10];break;
    case I::SettingsClickOpen: target=l.click_open_card;break;
    case I::SettingsItemCheckboxes: target=l.item_checkbox_row;break;
    case I::ListMtimeHint: target=l.mtime_style_card;break;
    case I::ListMtimeRange: target=vm.settings_mtime.style ? l.mtime_range_card : l.mtime_style_card;break;
    case I::ListMtimePalette: target=vm.settings_mtime.style ? l.mtime_palette_card : l.mtime_style_card;break;
    case I::SyncOneDrive: target=l.sync_row[0];break;
    case I::SyncSvn: target=l.sync_row[1];break;
    case I::SettingsFolderSort: target=l.folder_sort_card;break;
    case I::SettingsTextRender: target=l.text_render_card;break;
    case I::SettingsUiFontSize: target=l.ui_font_size_card;break;
    case I::SettingsWallpaper: target=l.wallpaper_card;break;
    case I::SettingsWallpaperLook: target=l.wallpaper_look_card;break;
    case I::SettingsWallpaperBlur: target=l.wallpaper_blur_card;break;
    case I::SettingsFrameLook: target=l.frame_look_card;break;
    case I::SettingsTrayIcon: target=l.tray_icon_card;break;
    case I::SettingsShelfShake: target=l.shelf_shake_row;break;
    case I::SettingsShelfSensitivity: target=l.shelf_sensitivity_card;break;
    case I::SettingsShelfPosition: target=l.shelf_position_card;break;
    case I::SettingsShelfAutoHide: target=l.shelf_auto_hide_row;break;
    case I::SettingsShowHidden: target=l.hidden_files_row;break;
    case I::SettingsShowProtected: target=l.protected_files_row;break;
    case I::PinnedNames: target=l.pinned_names_row;break;
    case I::AliasMark: target=l.alias_mark_row;break;
    case I::SettingsTreeSticky: target=l.tree_sticky_row;break;
    case I::SettingsScrollPastEnd: target=l.scroll_past_end_row;break;
    case I::ThumbCache: target=l.thumb_cache_row;break;
    case I::SettingsVerticalTabs: target=l.vertical_tabs_row;break;
    case I::TrayHideWhenEmpty: target=l.tray_hide_row;break;
    case I::SettingsLanDiscovery: target=l.lan_discovery_row;break;
    case I::SettingsLanCache: target=l.lan_cache_card;break;
    case I::SettingsNetworkRecent: target=l.network_recent_row;break;
    case I::SettingsRecentItems: target=l.recent_items_row;break;
    case I::NetworkShowHiddenShares: target=l.hidden_shares_row;break;
    case I::SettingsClearNetwork: target=l.network_clear_row;break;
    case I::SettingsHints: target=l.hints_row;break;
    case I::SettingsHintsReset: target=l.hints_reset_row;break;
    case I::SettingsTransfer: target=l.transfer_card;break;
    case I::SettingsDoubleClickInterval: target=l.double_click_interval_card;break;
    case I::SettingsBlankClickBack: target=l.blank_click_row;break;
    case I::SettingsWinE: target=l.integration_cover[2];break;
    case I::SettingsThisPc: target=l.integration_cover[1];break;
    case I::SettingsRecycleBin: target=l.recycle_bin_row;break;
    case I::SettingsExplorerWindows: target=l.explorer_windows_row;break;
    case I::SettingsShellTags: target=l.shell_tags_row;break;
    case I::SettingsChangeTracking: target=l.change_tracking_row;break;
    case I::SearchSwitch: target=l.search_master_row;break;
    case I::GlobalSearch: target=l.global_search_row;break;
    case I::GlobalSearchHotkey: target=l.global_search_hotkey_row;break;
    case I::GlobalSearchDoubleCtrl: target=l.global_search_double_ctrl_row;break;
    case I::GlobalSearchDoubleCtrlGap: target=l.global_search_gap_card;break;
    case I::GlobalSearchApps: target=l.global_search_apps_row;break;
    case I::GlobalSearchAppsFirst: target=l.global_search_apps_first_row;break;
    case I::DialogJumpBar: target=l.dialog_jump_row;break;
    case I::DialogJumpAuto: target=l.dialog_jump_auto_row;break;
    case I::DialogAdaptiveLegacy: target=l.dialog_adaptive_row;break;
    case I::SearchPinyin: target=l.search_pinyin_row;break;
    case I::JumpHistory: target=l.jump_history_row;break;
    case I::ContentIndexManage: target=l.content_header;break;
    case I::IndexLocation: target=l.index_path;break;
    case I::LocalDrives: if(!l.index_volume_rows.empty()) target=l.index_volume_rows.front();break;
    case I::Exclusions: target=l.index_exclude_action;break;
    case I::ServerFolders: target=l.network_action[0];break;
    case I::ReleaseNotes: target=l.release_card;break;
    case I::SettingsAutoUpdate: target=l.update_auto_row;break;
    case I::DownloadSourceTitle: target=l.pack_dl_row;break;
    case I::SettingsPageUiLayout:
    case I::UilSecStart: target=l.section[0];break;
    case I::LayoutRowSidebar: target=l.uil_seg_card[0];break;
    case I::LayoutTglTabs: target=l.uil_toggle_row[0];break;
    case I::LayoutRowAddress: target=l.uil_seg_card[2];break;
    case I::LayoutRowCommands: target=l.uil_seg_card[1];break;
    case I::UilToolbarLabels: target=l.uil_toggle_row[8];break;
    case I::LayoutTglStatus: target=l.uil_toggle_row[3];break;
    case I::UilView: target=l.uil_seg_card[4];break;
    case I::UilSecTitle: target=l.uil_tb_count>0 ? l.uil_tb_row[0] : l.uil_tb_actions;break;
    default: return 0;
    }
    return (std::max)(0.0f,target.top-l.content_origin-20*scale_);
}

float MainRenderer::SettingsMaxScroll(const WindowViewModel& vm, float window_w, float window_h) const {
    const D2D1_RECT_F rect = D2D1::RectF(0, 0, window_w, window_h);
    const SettingsLayout lay = MakeSettingsLayout(vm, rect, scale_, title_bar_height_,
                                                  status_height_, &painter_);
    const float view = (std::max)(0.0f, lay.content.bottom - lay.content.top);
    return (std::max)(0.0f, lay.content_h - view);
}

bool MainRenderer::SettingsScrollbarGeometry(const WindowViewModel& vm, float window_w, float window_h,
                                             D2D1_RECT_F& track, D2D1_RECT_F& thumb, float& max_scroll) const {
    const D2D1_RECT_F rect = D2D1::RectF(0, 0, window_w, window_h);
    const SettingsLayout lay = MakeSettingsLayout(vm, rect, scale_, title_bar_height_,
                                                  status_height_, &painter_);
    const float view = (std::max)(0.0f, lay.content.bottom - lay.content.top);
    max_scroll = (std::max)(0.0f, lay.content_h - view);
    if (lay.content_h <= view + 1.0f) return false;   // DrawSettings draws no bar
    glass::ScrollbarSpec bar = SettingsScrollbar(lay, scale_, vm);
    bar.offset = vm.settings_scroll;
    track = bar.viewport;
    thumb = glass::ScrollbarThumbRect(bar, scale_);
    return max_scroll > 0.0f && thumb.bottom > thumb.top;
}

} // namespace pulse::ui
