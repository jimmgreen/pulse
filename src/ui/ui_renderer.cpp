#include "glide_plate.h"
#ifdef PULSE_WINDOW_GLASS
#include "window_glass_surface.h"
#include "window_glass_thread.h"
#include "window_helpers.h"
#include "in_frame_flyout_glass.h"
#include "in_frame_probe_sink.h"
#include "main_live_glass.h"
#include "window_underlay_source.h"
#include "window_underlay_messages.h"
#include "../common/os_version.h"
#endif
#include "window_glass_preview_thumbs.h"
#include "tab_width_fit.h"
#include "pane_header_icons.h"
#include "tab_rows_layout.h"
#include "tab_pager_layout.h"
// ui_renderer.cpp — Chrome orchestration (title, toolbar, status, render).
#include "legacy_icons.h"
#include "drag_layout.h"
#include "drag_feedback.h"
#include "operation_flight.h"
#include "drag_drop.h"
#include "ui_renderer.h"
#include "glass_display_rate.h"
#include "window_glass_theme.h"
#include "sidebar_collapse_motion.h"
#include "window_action_icon.h"
#include "device_crumbs.h"
#include "vfs_crumbs.h"
#include "../fs/device_path.h"
#include "../app/cloud_roots.h"
#include "../app/extensions/vfs_path.h"
#include "snack_style.h"
#include "command_icons.h"
#include "toolbar_layout.h"
#include "ui_renderer_internal.h"
#include "../common/localization.h"
#include "../common/display_path.h"
#include "tab_shape.h"
#include "bloom_accent_picker.h"
#include "typography.h"
#include "../app/resource.h"
#ifdef PULSE_STARTUP_TRACE_DIAGNOSTICS
#include "../app/startup_trace.h"
#define PULSE_SCENE_MARK(label) app::startup_trace::Mark(label)
#else
#define PULSE_SCENE_MARK(label) ((void)0)
#endif
#include "../app/places.h"
#include "../common/text_format.h"
#include <windowsx.h>
#include <commctrl.h>
#include <d2d1effects.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <unordered_map>
#include <limits>
#include <string_view>

namespace pulse::ui {
namespace {
using IntegrationTabPlateObserver = void (*)(const MainRenderer*, uint64_t, uint64_t, float, D2D1_RECT_F, D2D1_RECT_F);
thread_local IntegrationTabPlateObserver integration_tab_plate_observer = nullptr;
}
// Test-only readback of the geometry already used by a real submitted frame.
// No renderer/class layout, animation timing or target is changed by observation.
void SetAnimationIntegrationTabPlateObserver(IntegrationTabPlateObserver observer) {
    if (observer && (!GetEnvironmentVariableW(L"PULSE_TEST_ANIMATION_INTEGRATION", nullptr, 0) ||
                     !GetEnvironmentVariableW(L"PULSE_TEST_ISOLATED_DESKTOP", nullptr, 0) ||
                     !GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", nullptr, 0))) return;
    integration_tab_plate_observer = observer;
}
namespace {
// Tokens the three status-bar mockups use that Theme has no slot for
// (pane_layout / drag_undo / file_ops_mockup.html :root): the accent made
// readable as ink (--accent-fg), its washes, the tertiary text, and the
// success / warning / danger inks with their soft fills.
struct MockupInk {
    D2D1_COLOR_F accent_fg, accent_soft, accent_soft2, text3;
    D2D1_COLOR_F ok, ok_soft, warn, warn_soft, danger, danger_soft;
};
MockupInk MakeMockupInk(const Theme& theme, bool dark) {
    MockupInk ink{};
    const bool high_contrast = IsHighContrast();
    if (high_contrast) {
        ink.accent_fg = theme.text;
    } else if (dark) {
        ink.accent_fg = GlassLinearLuminance(theme.accent) >= 0.50f
            ? theme.accent : MakeSnackPalette(theme, false).accent;
    } else {
        ink.accent_fg = GlassLinearLuminance(theme.accent) <= 0.05f
            ? theme.accent : MakeSnackPalette(theme, false).accent;
    }
    ink.accent_soft = WithAlpha(ink.accent_fg, dark ? 0.17f : 0.11f);
    ink.accent_soft2 = WithAlpha(ink.accent_fg, dark ? 0.28f : 0.19f);
    ink.text3 = theme.text_disabled;
    if (high_contrast) {
        ink.ok = ink.warn = ink.danger = theme.text;
        ink.ok_soft = ink.warn_soft = ink.danger_soft = theme.fill_hover;
        return ink;
    }
    // A theme pack's success / warning / danger, else the Fluent inks.
    ink.ok = SuccessInk(dark);
    ink.ok_soft = WithAlpha(ink.ok, ink.ok.a * (dark ? 0.14f : 0.10f));
    ink.warn = WarningInk(dark);
    ink.warn_soft = WithAlpha(ink.warn, ink.warn.a * (dark ? 0.12f : 0.10f));
    ink.danger = DangerInk(dark);
    ink.danger_soft = WithAlpha(ink.danger, ink.danger.a * (dark ? 0.12f : 0.09f));
    return ink;
}
// Prefer theme ink, but keep essential text readable against the actual plate.
D2D1_COLOR_F OperationPlateInk(D2D1_COLOR_F ink, D2D1_COLOR_F plate) {
    ink.a = 1.0f;
    if (GlassContrastRatio(ink, plate) >= 4.5f) return ink;
    const auto black = HexColor(0x000000);
    const auto white = HexColor(0xFFFFFF);
    return GlassContrastRatio(white, plate) >= GlassContrastRatio(black, plate) ? white : black;
}
// --shadow of the mockups: 0 8px 24px (dark 28px) plus 0 1px 3px. Not with a
// layer or clip pushed (DrawElevationShadow retargets the context).
void DrawFlyoutShadow(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, float scale, bool dark) {
    if (IsHighContrast()) return;
    DrawElevationShadow(dc, rect, radius, (dark ? 14.0f : 12.0f) * scale, 8.0f * scale,
                        dark ? D2D1::ColorF(0x000000, 0.45f) : D2D1::ColorF(0x303B50, 0.16f));
    DrawElevationShadow(dc, rect, radius, 1.5f * scale, 1.0f * scale,
                        dark ? D2D1::ColorF(0x000000, 0.35f) : D2D1::ColorF(0x303B50, 0.10f));
}
} // namespace

MainRenderer::MainRenderer()
    : owned_caches_(std::make_unique<RenderCaches>()), caches_(*owned_caches_) {}

MainRenderer::MainRenderer(RenderCaches& caches) : caches_(caches) {}

void MainRendererDeleter::operator()(MainRenderer* renderer) const noexcept {
    delete renderer;
}

MainRendererPtr MakeMainRenderer(RenderCaches& caches) {
    return MainRendererPtr(new MainRenderer(caches));
}

void MainRenderer::PauseWindowUnderlay(HWND hwnd) {
    sharp_underlay_active_ = false;
#ifdef PULSE_WINDOW_GLASS
    if (underlay_source_) {
        KillTimer(hwnd, kWindowUnderlayPoll);
        underlay_source_->Reset();
        underlay_source_.reset();
    }
    underlay_pass_.reset();
#else
    (void)hwnd;
#endif
}

bool MainRenderer::WindowUnderlayChanged(HWND hwnd) {
#ifdef PULSE_WINDOW_GLASS
    if (external_glass_backdrop_) return false;
    return underlay_source_ &&
        (underlay_source_->PollChanged(hwnd) ||
         (underlay_pass_ && underlay_pass_->NeedsLumaSettle(underlay_source_->FrameGeneration(), &glass_luma_grid_)));
#else
    (void)hwnd;
    return false;
#endif
}

void MainRenderer::SetExternalGlassBackdrop(bool active) noexcept {
    if (external_glass_backdrop_ == active) return;
    external_glass_backdrop_ = active;
    if (active) {
#ifdef PULSE_WINDOW_GLASS
        if (compositor_) PauseWindowUnderlay(compositor_->Hwnd());
        else underlay_pass_.reset();
        if (live_glass_) {
            if (compositor_) live_glass_->Detach(*compositor_);
            live_glass_.reset();
        }
        window_glass_.reset();
#endif
    } else if (external_embedded_active_) {
        external_embedded_active_ = false;
        external_embedded_handle_ = nullptr;
        external_embedded_gen_ = 0;
        ResetEmbeddedBackdrop();
    }
}

ExternalLumaResult MainRenderer::ApplyExternalGlassLuma(const uint32_t* pbgra, bool dark,
                                                        const WindowGlassSettings& settings,
                                                        bool dragging) noexcept {
    (void)dark;
#ifdef PULSE_WINDOW_GLASS
    if (!pbgra) return {};
    WindowGlassSettings eff = settings;
    eff.Normalize();
    if (MainLiveGlass::IsBatteryStatic(eff.battery)) {
        eff.custom = true;
        eff.dispersion = 0;
        eff.frost = (std::max)(eff.frost, 58);
    }
    // Text-footprint ink is stateless, so a local change may be visible
    // even if none of the wider, tracked UI zones flips.
    const auto before = glass_luma_grid_.Generation();
    auto result = glass_luma_grid_.UpdateExternalGrid(pbgra, motion::NowMs(), eff, dragging);
    if (eff.rate != 0 && glass_luma_grid_.Generation() != before) result.any_changed = true;
    return result;
#else
    (void)pbgra; (void)settings; (void)dragging;
    return {};
#endif
}

bool MainRenderer::SampleScreenRectBands(const RECT& win_client_screen, const RECT& popup_screen,
                                         bool dark, const WindowGlassSettings& settings,
                                         GlassBackdropZoneMetrics out_bands[16]) const noexcept {
    if (!out_bands) return false;
    const LONG win_w = win_client_screen.right - win_client_screen.left;
    const LONG win_h = win_client_screen.bottom - win_client_screen.top;
    if (!glass_luma_grid_.Valid() || win_w <= 0 || win_h <= 0 ||
        popup_screen.right <= popup_screen.left || popup_screen.bottom <= popup_screen.top) {
        ComputePopupBandMetrics(nullptr, 0, dark, settings, out_bands, nullptr, false);
        return false;
    }
    const D2D1_RECT_F norm{
        static_cast<float>(popup_screen.left - win_client_screen.left) / static_cast<float>(win_w),
        static_cast<float>(popup_screen.top - win_client_screen.top) / static_cast<float>(win_h),
        static_cast<float>(popup_screen.right - win_client_screen.left) / static_cast<float>(win_w),
        static_cast<float>(popup_screen.bottom - win_client_screen.top) / static_cast<float>(win_h)
    };
    return glass_luma_grid_.SampleRectBands(norm, dark, settings, out_bands);
}

bool MainRenderer::ApplyExternalEmbeddedBackdrop(HANDLE shared_handle, const RECT& area, uint64_t gen) noexcept {
#ifdef PULSE_WINDOW_GLASS
    if (!shared_handle || area.right <= area.left || area.bottom <= area.top) {
        if (!external_embedded_active_) return false;
        external_embedded_active_ = false;
        external_embedded_handle_ = nullptr;
        external_embedded_gen_ = 0;
        ResetEmbeddedBackdrop();
        return true;
    }
    if (!compositor_ || !compositor_->D2DDevice() || !compositor_->Dc() || !compositor_->GlassSourceDevice()) {
        return false;
    }
    ID2D1Device* const d2d_device = compositor_->D2DDevice();
    const bool same_handle = external_embedded_active_ &&
        external_embedded_handle_ == shared_handle &&
        embedded_backdrop_gpu_ != nullptr &&
        embedded_backdrop_gpu_device_ == d2d_device;
    const bool same_area =
        embedded_backdrop_area_.left == area.left &&
        embedded_backdrop_area_.top == area.top &&
        embedded_backdrop_area_.right == area.right &&
        embedded_backdrop_area_.bottom == area.bottom;
    if (same_handle && same_area && external_embedded_gen_ == gen && embedded_backdrop_) {
        return false;
    }
    if (!same_handle) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_tex;
        if (FAILED(compositor_->GlassSourceDevice()->OpenSharedResource(
                shared_handle, IID_PPV_ARGS(&shared_tex))) || !shared_tex) {
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGISurface> surface;
        if (FAILED(shared_tex.As(&surface)) || !surface) {
            return false;
        }
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
        if (FAILED(compositor_->Dc()->CreateBitmapFromDxgiSurface(
                surface.Get(), &props, &bmp)) || !bmp) {
            return false;
        }
        embedded_backdrop_gpu_ = std::move(bmp);
        embedded_backdrop_gpu_device_ = d2d_device;
        external_embedded_handle_ = shared_handle;
    }
    external_embedded_active_ = true;
    external_embedded_gen_ = gen;
    embedded_backdrop_area_ = area;
    auto backdrop = std::make_shared<EmbeddedBackdrop>();
    backdrop->bitmap = embedded_backdrop_gpu_;
    backdrop->d2d_device = d2d_device;
    backdrop->area = area;
    backdrop->generation = ++embedded_backdrop_generation_;
    embedded_backdrop_ = std::move(backdrop);
    embedded_backdrop_updated_this_frame_ = true;
    return true;
#else
    (void)shared_handle; (void)area; (void)gen;
    return false;
#endif
}

bool MainRenderer::GlassPopupsUseLiveBackdrop(const WindowGlassSettings& settings) noexcept {
#ifdef PULSE_WINDOW_GLASS
    return os::TrueWindowsBuild() >= 22000u &&
           settings.rate != 0 &&
           !MainLiveGlass::IsBatteryStatic(settings.battery);
#else
    (void)settings;
    return false;
#endif
}

#ifdef PULSE_WINDOW_GLASS
size_t MainRenderer::CollectGlassPanels(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                        std::array<GlassPanelSpec, 8>& out,
                                        D2D1_RECT_F* settings_content_rect,
                                        float* settings_content_radius) const {
    size_t count = 0;
    const auto push_glass_panel = [&](const GlassPanelSpec& spec) {
        if (count < out.size()) out[count++] = spec;
    };
    if (vm.settings_open) {
        const SettingsLayout slay = MakeSettingsLayout(
            vm, rect, scale_, title_bar_height_, status_height_, &painter_);
        if (settings_content_rect) *settings_content_rect = slay.content;
        if (settings_content_radius) *settings_content_radius = slay.content_radius;
        // Settings left navigation sits directly on the unified L0 crystal
        // glass shell (no extra glass box), matching the main sidebar.
        if (slay.content_radius > 0.0f) {
            push_glass_panel(MakeL2FrostedPanePanelPx(
                slay.content, scale_, GlassZoneId::SettingsPage, slay.content_radius / scale_));
        }
    } else {
        // Main sidebar sits directly on the clean, unified L0 liquid glass
        // shell (no extra SidebarCard glass box or drop shadow); only the
        // file list pane(s) and optional details inspector get preset-adaptive
        // crystal panels so the window breathes at maximum clarity.
        const bool split_panes = vm.pane_slots.size() > 1 || vm.layout_controls.pane_names.size() > 1;
        const auto push_pane = [&](const D2D1_RECT_F& pr, int idx) {
            const float card_top = split_panes ? pr.top : (std::min)(pr.bottom, pr.top + pane_header_height_);
            const D2D1_RECT_F card = D2D1::RectF(pr.left, card_top, pr.right, pr.bottom);
            if (card.right - card.left > 24.0f * scale_ &&
                card.bottom - card.top > 24.0f * scale_) {
                const GlassZoneId zone = idx == 0 ? GlassZoneId::FilePane : GlassZoneId::FilePane2;
                push_glass_panel(MakeL2FrostedPanePanelPx(card, scale_, zone, 12.0f));
            }
        };
        if (vm.pane_slots.empty()) {
            push_pane(ContentRect(rect.right, rect.bottom), 0);
        } else {
            for (size_t i = 0; i < vm.pane_slots.size(); ++i) {
                push_pane(vm.pane_slots[i].rect, static_cast<int>(i));
            }
        }
        if (vm.details_visible) {
            const D2D1_RECT_F det = DetailsPanelRect(rect.right, rect.bottom);
            if (det.right - det.left > 24.0f * scale_ &&
                det.bottom - det.top > 24.0f * scale_) {
                push_glass_panel(MakeL1FloatingGlassPanelPx(
                    det, scale_, GlassZoneId::DetailsPanel, 12.0f));
            }
        }
    }
    return count;
}

void MainRenderer::BuildWindowGlassScene(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                         WindowGlassScene& out) const {
    out = WindowGlassScene{};
    out.width = (std::max)(1, static_cast<int>(std::lround(rect.right - rect.left)));
    out.height = (std::max)(1, static_cast<int>(std::lround(rect.bottom - rect.top)));
    out.scale = scale_;
    const HWND hwnd = compositor_ ? compositor_->Hwnd() : nullptr;
    out.shell_radius_dip = hwnd ? WindowCornerRadiusDip(hwnd) : (os::TrueWindowsBuild() >= 22000u ? 8.0f : 0.0f);
    out.dark = vm.dark;
    out.is_settings = vm.settings_open;
    out.battery_static = MainLiveGlass::IsBatteryStatic(vm.window_glass.battery);
    out.settings = vm.window_glass;
    out.settings.Normalize();
    out.background_image = vm.background_image;
    out.material_generation = vm.theme_material_generation;
    out.tint_key = GlassTintKey();

    D2D1_RECT_F settings_content_rect{};
    float settings_content_radius = 0.0f;
    out.panel_count = CollectGlassPanels(vm, rect, out.panels,
                                         &settings_content_rect, &settings_content_radius);
    if (vm.settings_open && vm.settings_page == kSettingsPageNativeExtensions &&
        vm.settings_search_query.empty() &&
        settings_content_rect.right > settings_content_rect.left &&
        settings_content_rect.bottom > settings_content_rect.top) {
        const float pad_x = (settings_content_radius <= 0.0f) ? (4.0f * scale_) : 0.0f;
        out.embedded_capture_rect = RECT{
            (std::max)(0L, static_cast<LONG>(std::floor(settings_content_rect.left - pad_x))),
            (std::max)(0L, static_cast<LONG>(std::floor(settings_content_rect.top))),
            (std::min)(static_cast<LONG>(out.width), static_cast<LONG>(std::ceil(settings_content_rect.right + pad_x))),
            (std::min)(static_cast<LONG>(out.height), static_cast<LONG>(std::ceil(settings_content_rect.bottom))),
        };
    }
}
#endif

void MainRenderer::TrimGlassCaches() noexcept {
    const uint32_t target_w = compositor_ ? static_cast<uint32_t>((std::max)(0, compositor_->Width())) : 0u;
    const uint32_t target_h = compositor_ ? static_cast<uint32_t>((std::max)(0, compositor_->Height())) : 0u;
#ifdef PULSE_WINDOW_GLASS
    if (underlay_source_) underlay_source_->TrimOversizedBuffers();
    if (underlay_pass_) underlay_pass_->TrimCaches(target_w, target_h);
    if (window_glass_) window_glass_->TrimCaches();
#else
    (void)target_w; (void)target_h;
#endif
    if (!glass_backdrop_active_ || !last_settings_open_) {
        ResetEmbeddedBackdrop();
    }
    InvalidateGlassZoneCaches();
}

void MainRenderer::OnMinimize(HWND hwnd) {
    glass_style_.Reset();
    glass_brushes_.Reset();
    glass_preview_thumbs_.reset();
    for (auto& p : pane_glass_cols_cache_) p.reset();
    active_pane_glass_cols_ = nullptr;
    sidebar_glass_bands_cache_.reset();
    toolbar_glass_zones_cache_.reset();
    material_.ReleaseIfLoaded();
#ifdef PULSE_WINDOW_GLASS
    PauseWindowUnderlay(hwnd);
    if (live_glass_) {
        if (compositor_) live_glass_->Detach(*compositor_);
        live_glass_.reset();
    }
    window_glass_.reset();
    in_frame_flyout_.reset();
    // Keep glass_luma_grid_'s 4 KB CPU cells warm across minimize so restore Frame 1
    // never flashes wrong default text polarity before fresh luma arrives.
#else
    (void)hwnd;
#endif
    if (compositor_) {
        compositor_->TrimThreadGraphicsForBackground();
    }
}

bool MainRenderer::DrawWindowEffectThumb(const D2D1_RECT_F& preview, int effect_index, bool dark_wall,
                                         bool enabled, float radius_dip, D2D1_COLOR_F accent,
                                         const WindowGlassSettings& glass_settings) {
    if (!compositor_ || !compositor_->Dc()) return false;
    if (!glass_preview_thumbs_) glass_preview_thumbs_ = std::make_shared<WindowGlassPreviewThumbs>();
    return glass_preview_thumbs_->DrawWindowEffectThumb(
        compositor_->Dc(), preview, effect_index, dark_wall, enabled, scale_, radius_dip, accent, glass_settings);
}

bool MainRenderer::DrawLiquidGlassStyleThumb(const D2D1_RECT_F& preview, int preset_index, bool dark_wall,
                                             float radius_dip) {
    if (!compositor_ || !compositor_->Dc()) return false;
    if (!glass_preview_thumbs_) glass_preview_thumbs_ = std::make_shared<WindowGlassPreviewThumbs>();
    return glass_preview_thumbs_->DrawLiquidGlassStyleThumb(
        compositor_->Dc(), preview, preset_index, dark_wall, scale_, radius_dip);
}

void MainRenderer::SetCompositor(Compositor* comp) {
    ai_panel_.SetFlyoutPainter([this](const D2D1_RECT_F& r, float radius, Theme& ink, float opacity) {
        return DrawInFrameFlyout(r, radius, ink, opacity);
    });
    // AI 面板在玻璃模式下用的 LiquidGlassUI 面板和控件。
    ai_panel_.SetGlassPainters(
        [this](const D2D1_RECT_F& r) { return glass_style_.Draw(GlassPart::Pane, r); },
        [this](GlassWidget kind, const D2D1_RECT_F& r, const fluent::ControlState& state, D2D1_COLOR_F color,
               float position, int stops, std::wstring_view label) {
            if (glass_style_.Widget(kind, r, state, color, position, stops, label)) return true;
            // 玻璃板（Pane / 弹出面）里不再叠玻璃：按钮、选中的安静按钮和 Chip 换成
            // LiquidGlassUI 板内的平面胶囊（淡白层 + 细线），悬停是很淡的一层；
            // 强调色按钮由调用方画实色胶囊。
            const bool active = state.hovered || state.pressed;
            switch (kind) {
            case GlassWidget::Quiet:
                // 打开 / 选中：比悬停深一档的淡墨胶囊（白底板上白胶囊看不见）。
                if (state.checked || state.selected || active) return glass_style_.Draw(GlassPart::Hover, r, true);
                return glass_style_.Active();
            case GlassWidget::Button:
            case GlassWidget::Chip:
                return glass_style_.Draw(GlassPart::Field, r, active);
            default:
                return false;
            }
        });
    brGlassTextShadow_.reset();
    paneHeaderStroke_.reset();
    link_arrow_geometry_.reset();
    tray_shadows_.clear();
    ClearTextWidthCache();
    sized_icon_formats_.clear();
    empty_state_svg_.reset();
    no_selection_svg_.reset();
    recent_empty_svg_.reset();
    starred_empty_svg_.reset();
    exclude_empty_svg_.reset();
    fluent_svgs_.clear();
    fluent_svg_failed_.clear();
    fluent_bitmaps_.clear();
    pane_zoom_motion_ = {};
    split_pane_motion_ = {};
    split_target_primed_ = false;
    icon_color_matrix_.reset();
    icon_color_matrix_dc_ = nullptr;
    content_tab_identity_ = 0;
    fluent_raster_dc_.reset();
    empty_state_svg_dc_.reset();
    app_icon_bitmaps_.clear();
    app_icon_dc_ = nullptr;
    ai_panel_.ReleaseDeviceResources();
    ReleaseAiIcons();
    // The rest drawn from the old device goes too: after a device loss the
    // recovered window must not keep the old device (~40 MB) alive.
    brBg_.reset(); brText_.reset(); brTextSecondary_.reset(); brTextDisabled_.reset();
    brFillHover_.reset(); brFillPressed_.reset(); brFillSelected_.reset(); brFillInput_.reset();
    brNameExt_.reset(); brStrokeCard_.reset(); brStrokeDivider_.reset(); brAccent_.reset();
    brAccentHover_.reset(); brAccentText_.reset(); brTagDot_.reset(); brDanger_.reset();
    brDangerHover_.reset(); brCapacityInk_.reset(); brCapacityStrong_.reset(); brScrollbar_.reset();
    brIconFolder_.reset(); brIconFile_.reset(); brIconTone_.reset(); brEmptyFolder_.reset();
    brFpsBg_.reset(); brFpsText_.reset(); brFolderCard_.reset();
    for (auto& skin : folder_card_skins_) {
        for (auto& level : skin.cover) level.reset();
        skin.mini.reset();
        skin.tried = false;
    }
    folder_card_tints_.clear();
    for (int i = 0; i < 2; ++i) {
        folder_card_veil_[i].reset();
        folder_card_rim_[i].reset();
        folder_card_spec_[i].reset();
        folder_card_shadow_[i].reset();
    }
    folder_card_sheen_.reset();
    folder_card_glass_built_ = -1;
    folder_card_dc_ = nullptr;
    glass_style_.Reset();
    empty_folder_dc_ = nullptr;
    logo_bitmap_.reset();
    logo_dc_ = nullptr;
    hover_frame_bitmap_.reset();
    hover_frame_device_.reset();
    wall_gradient_.reset();
    wall_gradient_device_.reset();
    glass_brushes_.Reset();
#ifdef PULSE_WINDOW_GLASS
    if (compositor_) PauseWindowUnderlay(compositor_->Hwnd());
    else underlay_pass_.reset();
    if (live_glass_ && compositor_) live_glass_->Detach(*compositor_);
    live_glass_.reset();
#endif
    compositor_ = comp;
    external_glass_backdrop_ = false;
    external_embedded_active_ = false;
    external_embedded_handle_ = nullptr;
    external_embedded_gen_ = 0;
    ResetEmbeddedBackdrop();
    window_glass_.reset();
    in_frame_flyout_.reset();
    glass_preview_thumbs_.reset();
    material_.SetCompositor(comp);
    painter_.SetCompositor(comp);
    painter_.BindGlass(&glass_style_);
    if (!comp) {
        // Closing one window must not empty the caches the others draw from.
        if (owned_caches_) ResetRenderCaches(*owned_caches_);
        preview_mono_format_.reset();
        details_mono_format_.reset();
    }
    else {
        icon_cache_.SetDeviceContext(comp->Dc());
        icon_theme_cache_.SetDeviceContext(comp->Dc());
        open_with_icons_.SetDeviceContext(comp->Dc());
        thumbnail_cache_.SetDeviceContext(comp->Dc());
        folder_thumbnail_cache_.SetDeviceContext(comp->Dc());
        details_cache_.SetDeviceContext(comp->Dc());
        hover_cache_.SetDeviceContext(comp->Dc());
        // The hover card: cheap pictures first, and a decode left behind by
        // the pointer is given up after 400 ms when another file waits.
        hover_cache_.SetRequestFlags(ipc::kPreviewRequestFlagCard);
        hover_cache_.SetAbandonStaleMs(400);
    }
}

void MainRenderer::InvalidateTypography() {
    ClearTextWidthCache();
    cell_text_widths_.clear();
    auto_widths_scale_ = -1.0f;
    sized_icon_formats_.clear();
    preview_mono_format_.reset();
    details_mono_format_.reset();
    painter_.InvalidateTypography();
}
void MainRenderer::SetIconNotifyWindow(HWND hwnd) {
    // The caches may be shared by every Pulse window (RenderCaches): each
    // renderer registers its own window and leaves the others in place.
    if (notify_hwnd_ && notify_hwnd_ != hwnd) {
        ReleaseWallViews();
        icon_cache_.RemoveNotifyWindow(notify_hwnd_);
        icon_theme_cache_.RemoveNotifyWindow(notify_hwnd_);
        open_with_icons_.RemoveNotifyWindow(notify_hwnd_);
        thumbnail_cache_.RemoveNotifyWindow(notify_hwnd_);
        folder_thumbnail_cache_.RemoveNotifyWindow(notify_hwnd_);
        details_cache_.RemoveNotifyWindow(notify_hwnd_);
        hover_cache_.RemoveNotifyWindow(notify_hwnd_);
    }
    notify_hwnd_ = hwnd;
    if (hwnd) {
        icon_cache_.AddNotifyWindow(hwnd);
        icon_theme_cache_.AddNotifyWindow(hwnd);
        open_with_icons_.AddNotifyWindow(hwnd);
        thumbnail_cache_.AddNotifyWindow(hwnd);
        folder_thumbnail_cache_.AddNotifyWindow(hwnd);
        details_cache_.AddNotifyWindow(hwnd);
        hover_cache_.AddNotifyWindow(hwnd);
    }
}

void MainRenderer::SetScale(float scale) {
    if (scale_ != scale) {
        tray_shadows_.clear();
        preview_mono_format_.reset();
        details_mono_format_.reset();
        sized_icon_formats_.clear();
        ClearTextWidthCache();
    }
    scale_ = scale;
    title_bar_height_ = (embedded_ ? embedded_top_dip_ : std::round(kTitleBarHeight * typography::UiChromeScale())) * scale;
    toolbar_height_ = ToolbarHeightDip() * scale;
    status_height_ = StatusHeightDip() * scale;
    sidebar_width_ = sidebar_width_dip_ * scale;
    pane_header_height_ = (pane_header_folded_ ? 0.0f : PaneHeaderDip()) * scale;
    column_header_height_ = std::round(32.0f * typography::UiChromeScale()) * scale;
    SetRowIconDip(std::round(16.0f * typography::UiChromeScale()));
    row_height_ = row_height_dip_ * scale;
    margin_ = (floating_chrome_ ? 12.0f : 4.0f) * scale;
    gap_ = (gap_dip_ + (floating_chrome_ ? 8.0f : 0.0f)) * scale;
    control_gap_ = 4.0f * scale;
    painter_.SetScale(scale);
    icon_cache_.SetScale(scale);
}

void MainRenderer::SetEmbedded(float top_dip, float bottom_dip) {
    embedded_ = true;
    vertical_tabs_ = false;
    favorites_bar_ = false;
    ui_chrome_ = {};
    embedded_top_dip_ = top_dip;
    embedded_bottom_dip_ = bottom_dip;
    SetDetailsPanelVisible(false);
    SetScale(scale_);
}

float MainRenderer::SidebarOwnWidth(float window_width) const {
    if (SidebarUndocked()) return 0.0f;
    const float rail = kSidebarRailWidthDip * scale_;
    if (SidebarAutoCollapsed(window_width) || collapse_value_ >= 1.0f) return rail;
    const float full = SidebarFullWidth(window_width);
    return collapse_value_ <= 0.0f ? full : full + (rail - full) * collapse_value_;
}

float MainRenderer::EffectiveSidebarWidth(float window_width) const {
    return SidebarOwnWidth(window_width) + AiDockWidth(window_width);
}

// The title bar (brand, toggle, tabs) keeps the user's sidebar: the docked
// assistant folding the sidebar to its rail does not move it.
float MainRenderer::TitleSidebarWidth(float window_width) const {
    if (ai_rail_ && !user_sidebar_collapsed_ && window_width / scale_ >= kSidebarRailWindowDip)
        return SidebarFullWidth(window_width);
    return SidebarOwnWidth(window_width);
}

float MainRenderer::AiDockWidth(float window_width) const {
    return ai_panel_.DockWidth(window_width, kSidebarRailWidthDip * scale_, scale_);
}

D2D1_RECT_F MainRenderer::AiColumnRect(float w, float h) const {
    // Beside the sidebar on the panes' side: right of a left sidebar, left of a right one.
    const float own = SidebarOwnWidth(w), dock = AiDockWidth(w);
    const float left = SidebarOnRight() ? w - own - dock : own;
    const float top = title_bar_height_ + (FullWidthRows() && !embedded_ ? toolbar_height_ : 0.0f);
    return D2D1::RectF(left, top, left + dock, h - SidebarBottomChromeHeight());
}

D2D1_RECT_F MainRenderer::AiFloatingArea(float w, float h) const {
    return D2D1::RectF(0.0f, title_bar_height_, w, h - BottomChromeHeight());
}

void MainRenderer::SetAiPanel(bool open, AiPanelMode mode, bool animate) {
    ai_panel_.SetState(open, mode, animate);
    ai_rail_ = open && mode == AiPanelMode::Docked;
    ApplySidebarCollapse(animate);
}

void MainRenderer::SetSidebarCollapsed(bool on, bool animate) {
    user_sidebar_collapsed_ = on;
    ApplySidebarCollapse(animate);
}

void MainRenderer::ApplySidebarCollapse(bool animate) {
    const bool on = user_sidebar_collapsed_ || ai_rail_;
    if (on == sidebar_collapsed_) return;
    sidebar_collapsed_ = on;
    if (on) SetSidebarPeek(false);
    if (animate && motion::SystemAnimationsEnabled()) {
        collapse_from_ = collapse_value_;
        collapse_start_ = motion::NowMs();
        collapse_anim_ = true;
    } else {
        collapse_anim_ = false;
        collapse_value_ = on ? 1.0f : 0.0f;
    }
}

float MainRenderer::SidebarFullWidth(float window_width) const {
    const float window_dip = window_width / scale_;
    const bool details_open = details_visible_ && !DetailsAtBottom() &&
        window_dip >= DetailsVisibleWindowDip(EmbeddedPickerLayout(), embedded_picker_preview_forced_, embedded_picker_preview_min_dip_);
    const float max_dip = MaxSidebarWidthDip(window_dip, details_width_, details_open,
                                             2.0f * gap_ / scale_);
    return (std::min)(sidebar_width_dip_, max_dip) * scale_;
}

// The preferred width is only capped while drawing, so narrowing the window pushes
// the panel back temporarily and widening it restores what the user dragged.
float MainRenderer::DetailsPanelWidth(float window_w) const {
    if (DetailsAtBottom()) return 0.0f;  // the bottom dock takes height instead
    const float window_dip = window_w / scale_;
    if (window_dip < DetailsVisibleWindowDip(EmbeddedPickerLayout(), embedded_picker_preview_forced_, embedded_picker_preview_min_dip_)) return 0.0f;
    const float open = details_anim_ ? details_value_ : (details_visible_ ? 1.0f : 0.0f);
    if (open <= 0.0f) return 0.0f;
    const float max_dip = MaxDetailsWidthDip(window_dip, sidebar_width_dip_,
                                             (window_dip < kSidebarRailWindowDip || sidebar_collapsed_),
                                             2.0f * gap_ / scale_);
    return std::round(((std::min)(details_width_, max_dip) * scale_ + gap_) * open);
}

float MainRenderer::SidebarMaxWidthDip(float window_w) const {
    const float window_dip = window_w / scale_;
    const bool details_open = details_visible_ && !DetailsAtBottom() &&
        window_dip >= DetailsVisibleWindowDip(EmbeddedPickerLayout(), embedded_picker_preview_forced_, embedded_picker_preview_min_dip_);
    return MaxSidebarWidthDip(window_dip, details_width_, details_open, 2.0f * gap_ / scale_);
}

float MainRenderer::DetailsMaxWidthDip(float window_w) const {
    const float window_dip = window_w / scale_;
    return MaxDetailsWidthDip(window_dip, sidebar_width_dip_,
                              (window_dip < kSidebarRailWindowDip || sidebar_collapsed_), 2.0f * gap_ / scale_);
}

D2D1_RECT_F MainRenderer::PaneColumnRect(float w, float h) const {
    float left = SidebarLeadingInset(w) + gap_;
    float top = title_bar_height_ + toolbar_height_ + gap_;
    float bottom = h - BottomChromeHeight() - gap_;
    float right = w - gap_ - SidebarTrailingInset(w) - DetailsPanelWidth(w);
    if (extension_dock_visible_) {
        const D2D1_RECT_F dock = ExtensionDockRect(w, h);
        if (dock.right > dock.left) {
            // Twice the 间距 gap between the panes and the dock (8 DIP by default).
            if (ExtensionDockAtBottom()) bottom = dock.top - 2.0f * gap_;
            else right = dock.left - 2.0f * gap_;
        }
    }
    return D2D1::RectF(left, top, right, bottom);
}
D2D1_RECT_F MainRenderer::ContentRect(float w, float h) const {
    D2D1_RECT_F rc = PaneColumnRect(w, h);
    rc.bottom -= DetailsPanelHeight(w, h);
    return rc;
}
// 详情在底部: the dock is as tall as the user dragged it, capped so the list
// keeps kListMinHeightDip; a column that cannot fit the minimum hides it, the
// way a narrow window hides the right-hand panel.
float MainRenderer::DetailsMaxHeightDip(float window_w, float window_h) const {
    const D2D1_RECT_F column = PaneColumnRect(window_w, window_h);
    return MaxDetailsHeightDip((column.bottom - column.top) / scale_, gap_ / scale_);
}
float MainRenderer::DetailsPanelHeight(float window_w, float window_h) const {
    if (!DetailsAtBottom()) return 0.0f;
    const float open = details_anim_ ? details_value_ : (details_visible_ ? 1.0f : 0.0f);
    if (open <= 0.0f) return 0.0f;
    const float max_dip = DetailsMaxHeightDip(window_w, window_h);
    if (max_dip < kDetailsMinHeightDip) return 0.0f;
    return std::round(((std::min)(details_height_, max_dip) * scale_ + gap_) * open);
}
D2D1_RECT_F MainRenderer::ExtensionDockRectFor(float w, float h, int dock_override) const {
    const float right = w - gap_ - SidebarTrailingInset(w) - DetailsPanelWidth(w);
    const float left = SidebarLeadingInset(w) + gap_;
    const float top = title_bar_height_ + toolbar_height_ + gap_;
    const float bottom = h - BottomChromeHeight() - gap_;
    if (ExtensionDockAtBottomFor(dock_override)) {
        // Under the panes: the list keeps kListMinHeightDip above the band.
        const float band = kExtensionDockHeightDip * scale_;
        if (right - left < kExtensionDockWidthDip * scale_ ||
            bottom - top - band - 2.0f * gap_ < kListMinHeightDip * scale_) return {};  // PaneColumnRect's gap
        return {left, bottom - band, right, bottom};
    }
    if (right - left < 688.0f * scale_) return {};
    return {right - kExtensionDockWidthDip * scale_, top, right, bottom};
}
D2D1_RECT_F MainRenderer::ExtensionDockRect(float w, float h) const {
    return ExtensionDockRectFor(w, h, extension_dock_override_);
}
void MainRenderer::DrawExtensionDockTabStrip(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme) {
    if (!compositor_ || !compositor_->Dc() || !vm.extension_dock.ShowTabStrip()) return;
    const D2D1_RECT_F dock = ExtensionDockRectFor(rect.right, rect.bottom, vm.extension_dock.dock_override);
    if (dock.right <= dock.left || dock.bottom <= dock.top) return;
    const auto geom = ComputeExtensionDockGeometry(
        ExtensionDockRectF{dock.left, dock.top, dock.right, dock.bottom},
        vm.extension_dock.tabs.size(), scale_);
    if (geom.strip.Empty()) return;

    ID2D1DeviceContext* dc = compositor_->Dc();
    const D2D1_RECT_F strip_rc = D2D1::RectF(geom.strip.left, geom.strip.top, geom.strip.right, geom.strip.bottom);
    const float radius = theme.radius_control * scale_;
    MakeBrush(dc, theme.surface_card, brBg_);
    dc->FillRoundedRectangle(D2D1::RoundedRect(strip_rc, radius, radius), brBg_.get());
    MakeBrush(dc, theme.stroke_card, brStrokeCard_);
    dc->DrawLine(D2D1::Point2F(strip_rc.left, strip_rc.bottom - 0.5f),
                 D2D1::Point2F(strip_rc.right, strip_rc.bottom - 0.5f),
                 brStrokeCard_.get(), 1.0f);

    const float tab_radius = std::max(4.0f * scale_, (theme.radius_control - 2.0f) * scale_);
    const size_t count = std::min(vm.extension_dock.tabs.size(), geom.tabs.size());
    for (size_t i = 0; i < count; ++i) {
        const auto& tab = vm.extension_dock.tabs[i];
        const auto& tr = geom.tabs[i];
        if (tr.tab.Empty()) continue;
        const D2D1_RECT_F tab_rc = D2D1::RectF(tr.tab.left, tr.tab.top, tr.tab.right, tr.tab.bottom);
        const bool active = tab.active || static_cast<int>(i) == vm.extension_dock.active_index;
        const bool close_hot = IsHovered(vm, HitTestResult::ExtensionDockTabClose, static_cast<int>(i));
        const bool tab_hot = close_hot || IsHovered(vm, HitTestResult::ExtensionDockTab, static_cast<int>(i));
        if (active) {
            painter_.FillRoundedRect(tab_rc, tab_radius, theme.fill_selected);
            if (!IsHighContrast()) {
                const float ind_h = 2.0f * scale_;
                const float ind_inset = 6.0f * scale_;
                if (tab_rc.right - tab_rc.left > ind_inset * 2.0f + 4.0f * scale_) {
                    MakeBrush(dc, theme.accent, brAccent_);
                    FillRoundedRect(dc, brAccent_.get(), tab_rc.left + ind_inset,
                                    tab_rc.bottom - ind_h,
                                    tab_rc.right - tab_rc.left - ind_inset * 2.0f,
                                    ind_h, ind_h * 0.5f);
                }
            } else {
                painter_.StrokeRoundedRect(tab_rc, tab_radius, theme.accent, 1.5f * scale_);
            }
        } else if (tab_hot) {
            painter_.FillRoundedRect(tab_rc, tab_radius, theme.fill_hover);
        }

        const D2D1_COLOR_F fg = active ? theme.text : theme.text_secondary;
        float text_left = tab_rc.left + 8.0f * scale_;
        const float text_right = !tr.close.Empty()
            ? tr.close.left - 4.0f * scale_
            : tab_rc.right - 6.0f * scale_;
        if (tab.icon_id != 0 && text_right - text_left > 20.0f * scale_) {
            const float icon_sz = 14.0f * scale_;
            const float icon_y = 0.5f * (tab_rc.top + tab_rc.bottom - icon_sz);
            DrawExtensionIcon(dc, tab.icon_id,
                              D2D1::RectF(text_left, icon_y, text_left + icon_sz, icon_y + icon_sz),
                              active ? theme.accent : fg, &theme, std::max(1.0f, 1.2f * scale_));
            text_left += icon_sz + 5.0f * scale_;
        }
        if (text_right > text_left + 4.0f * scale_ && !tab.title.empty()) {
            MakeBrush(dc, fg, brText_);
            DrawTextEndEllipsis(compositor_, compositor_->SmallFormat(), brText_.get(),
                                tab.title, text_left, tab_rc.top,
                                text_right - text_left, tab_rc.bottom - tab_rc.top);
        }
        if (!tr.close.Empty()) {
            const D2D1_RECT_F close_rc = D2D1::RectF(tr.close.left, tr.close.top, tr.close.right, tr.close.bottom);
            if (close_hot) {
                painter_.FillRoundedRect(close_rc, 4.0f * scale_, theme.fill_hover);
            }
            DrawIconText(close_rc.left, close_rc.top, close_rc.right - close_rc.left,
                         close_rc.bottom - close_rc.top, kIconCloseSmall, L"x",
                         close_hot ? theme.text : theme.text_secondary, 0.58f);
        }
    }
}
D2D1_RECT_F MainRenderer::TitleBarRect(float w) const {
    return D2D1::RectF(0, 0, w, title_bar_height_);
}

namespace {
// Width of a toolbar command (icon + label [+ chevron]) sized to its label, so
// Sort, Filter and Group keep even spacing and each chevron sits 4 DIP after its
// text. Layout is queried many times per frame (paint, hit tests): small cache.
float ToolbarCommandWidth(const fluent::Painter& painter, IDWriteTextFormat* format,
                          l10n::StringId id, const wchar_t* glyph, bool drop_down,
                          float scale, float fallback_dip) {
    struct Entry { int id = -1; float scale = 0.0f, font = 0.0f; const void* format = nullptr;
                   std::wstring text; float width = 0.0f; };
    thread_local Entry cache[3];
    const std::wstring text(l10n::Get(id));
    const float font = format ? format->GetFontSize() : 0.0f;
    for (const Entry& e : cache)
        if (e.id == static_cast<int>(id) && e.scale == scale && e.font == font &&
            e.format == format && e.text == text)
            return e.width;
    const float bare = painter.MeasureButtonWidth(L"", glyph, drop_down);
    const float full = painter.MeasureButtonWidth(text, glyph, drop_down);
    // No text measurement available (no device yet): keep the fixed width.
    const float width = format && full > bare ? full : fallback_dip * scale;
    // One slot per button: reuse its slot, else the first free one.
    Entry* slot = &cache[2];
    for (Entry& e : cache)
        if (e.id == static_cast<int>(id) || e.id < 0) { slot = &e; break; }
    *slot = {static_cast<int>(id), scale, font, format, text, width};
    return width;
}
} // namespace

float MainRenderer::ToolbarGroupWidth(float w) const {
    if (toolbar_group_ < 0 || !toolbar_show_group_) return 0.0f;
    // Narrow windows: icon only, like Sort and Filter.
    if (ToolbarSpan(w) < 700.0f * scale_) return 32.0f * scale_;
    if (!ui_chrome_.toolbar_labels && toolbar_group_ == 0) return 32.0f * scale_;
    if (toolbar_group_ > 0) {
        // Icon 30 + label + 6 + clear button 28 DIP, so the x sits next to the
        // text instead of at the end of a fixed 212 DIP pill.
        IDWriteFactory2* factory = compositor_ ? compositor_->DwriteFactory() : nullptr;
        if (!factory) return 212.0f * scale_;
        const float label = std::ceil(MeasureTextWidth(factory, compositor_->TextFormat(), ToolbarGroupLabel()));
        return std::min(label + 64.0f * scale_, 212.0f * scale_);
    }
    return ToolbarCommandWidth(painter_, compositor_ ? compositor_->TextFormat() : nullptr,
                               l10n::StringId::ToolbarGroup, L"\xF168", true, scale_, 108.0f);
}

namespace { constexpr float kTabSwitcherDip = 60.0f; }  // .tsw: 8 + icon 16 + 4 + count + chevron 12 + 8

ToolbarLayout MainRenderer::ToolbarLayoutAt(float w, float create_width, float filter_expand) const {
    const float left = ToolbarLeft(w), right = ToolbarRight(w);
    // With the commands in the address row New's width also shortens the address
    // bar, so callers that pass 0 (★⌄, breadcrumbs) must see the same bar.
    if (!embedded_ && (create_width > 0.0f || InlineCommands())) create_width = NewButtonWidthPx(ToolbarCompact(w));
    const float group_width = ToolbarGroupWidth(w);
    IDWriteTextFormat* format = compositor_ ? compositor_->TextFormat() : nullptr;
    // Hidden ones pass -1 (MakeToolbarLayout); an opening filter shows anyway.
    const float sort_width = !toolbar_show_sort_ ? -1.0f : !ui_chrome_.toolbar_labels ? 32.0f * scale_
        : ToolbarCommandWidth(painter_, format, l10n::StringId::ToolbarSort, L"\xE8CB", true, scale_, 88.0f);
    const float filter_width = !toolbar_show_filter_ ? -1.0f : !ui_chrome_.toolbar_labels ? 32.0f * scale_
        : ToolbarCommandWidth(painter_, format, l10n::StringId::ToolbarFilter, kIconFilter, false, scale_, 88.0f);
    const float selection_span = selection_count_ > 0 && !embedded_ && !pin_drop_mode_
        ? SelectionChipSpan(scale_, SelectionChipLabelWidth(w, selection_count_), selection_actions_) : 0.0f;
    ToolbarPinOptions pins;
    pins.view_slots = pin_view_slots_;
    pins.right_from = pin_right_from_;
    pins.view_order = toolbar_view_order_;
    pins.app_from = pin_app_from_;
    pins.drop_mode = pin_drop_mode_ && !embedded_;
    pins.separators = pins.drop_mode ? 0 : pin_separators_;
    pins.hidden = pins.drop_mode ? 0 : pin_hidden_;
    pins.label_width = pins.drop_mode ? ToolbarPinLabelWidth() : 0.0f;
    // 命令栏在底部 with 按钮文字: the pinned actions carry their names too
    // (效果图 v3 极光), when the row has room for all of them (MakeToolbarLayout).
    if (!pins.drop_mode && CommandRowAtBottom() && ui_chrome_.toolbar_labels && !ToolbarCompact(w) && format) {
        if (pin_name_scale_ != scale_) {
            pin_name_widths_.clear();
            pin_name_scale_ = scale_;
        }
        for (size_t i = 0; i < pin_names_.size() && i < pins.widths.size(); ++i) {
            const std::wstring& name = pin_names_[i];
            if (name.empty()) continue;
            auto known = std::find_if(pin_name_widths_.begin(), pin_name_widths_.end(),
                                      [&](const auto& e) { return e.first == name; });
            if (known == pin_name_widths_.end()) {
                if (pin_name_widths_.size() >= 64) pin_name_widths_.clear();
                pin_name_widths_.emplace_back(name, painter_.MeasureButtonWidth(name, L"\xE8C8", false));
                known = std::prev(pin_name_widths_.end());
            }
            pins.widths[i] = known->second;
        }
    }
    if (InlineCommands()) {
        // Wide floating rows keep the location fields together and dock actions at the end.
        // Paste stays on Ctrl+V and the context menus, not the row.
        // Refresh lives on F5 and the address bar's menu; Sort, Group and Filter share the last
        // segment's menu. Split panes keep their own view buttons, so only Sort joins the row then.
        const float gap = 4.0f * scale_, button = 32.0f * scale_, divider = 9.0f * scale_;
        const float seg_button = 30.0f * scale_, seg_pad = 2.0f * scale_;
        const int segments = pane_header_folded_ ? 3 : 1;
        const float view_group = 2.0f * seg_pad + static_cast<float>(segments) * seg_button;
        const float row_left = left + margin_, row_right = right - margin_;
        const float span_dip = (row_right - row_left) / scale_;
        float search_w = 0.0f;
        if (!search_hidden_) {
            search_w = span_dip < 640.0f ? button
                : (search_pref_dip_ > 0.0f ? search_pref_dip_ : std::clamp(span_dip * 0.2f, 160.0f, 248.0f)) * scale_;
        }
        const bool grouped = floating_chrome_ && !TitleAddress() && span_dip >= 740.0f && search_w > 0.0f;
        const float field_gap = (grouped ? 10.0f : 6.0f) * scale_;
        const float action_gap = (grouped ? 16.0f : 6.0f) * scale_;
        const float fixed = create_width + divider + view_group + field_gap + action_gap +
                            (search_w > 0.0f ? search_w + gap : 0.0f) + button;
        const ResponsiveNavigation nav = MakeResponsiveNavigation(right, left, title_bar_height_, margin_, scale_,
                                                                  navigation_can_forward_, -1.0f, 0.0f, BarHeightDip());
        const float nav_right = nav.address.left;
        if (search_w > 0.0f && search_min_dip_ > 0.0f) {
            // An active search borrows from the address bar, leaving it 120 DIP.
            const float room = row_right - nav_right - (fixed - search_w) - 120.0f * scale_;
            search_w = (std::max)(search_w, (std::min)(search_min_dip_ * scale_, room));
        }
        ToolbarLayout out;
        out.navigation = nav.navigation;
        out.navigation[3] = {};
        out.navigation_tier = nav.tier;
        out.narrow = true;
        const float field_top = nav.address.top, field_bottom = nav.address.bottom;
        const float cy = (field_top + field_bottom) * 0.5f;
        const float half = (std::min)(16.0f, BarHeightDip() * 0.5f - 4.0f) * scale_;
        const float top = cy - half, bottom = cy + half;
        float x = row_right;
        out.commands[6] = {x - button, top, x, bottom};                       // details pane
        x = out.commands[6].left - gap;
        if (!grouped) {
            out.search = {x - search_w, field_top, x, field_bottom};
            x = out.search.left - action_gap;
        }
        const float group_left = x - view_group;
        float sx = group_left + seg_pad;
        if (pane_header_folded_) {
            out.view_details = {sx, top + seg_pad, sx + seg_button, bottom - seg_pad};
            out.view_icons = {sx + seg_button, top + seg_pad, sx + 2.0f * seg_button, bottom - seg_pad};
            sx += 2.0f * seg_button;
        }
        if (toolbar_show_sort_) out.sort = {sx, top + seg_pad, sx + seg_button, bottom - seg_pad};
        x = group_left - divider;
        out.create = {x - create_width, top, x, bottom};
        x = out.create.left;
        if (grouped) {
            x -= action_gap;
            out.search = {x - search_w, field_top, x, field_bottom};
            x = out.search.left;
        }
        const float address_right = (std::max)(nav_right, x - field_gap);
        out.address = {nav_right, field_top, address_right, field_bottom};
        out.address_text = out.address;
        if (!embedded_ && !TabStripShown()) {
            const float t = (title_bar_height_ - 32.0f * scale_) * 0.5f;
            const float bx = std::max(title_brand_width_, 78.0f * scale_);
            out.tab_list = {bx, t, bx + kTabSwitcherDip * scale_, t + 32.0f * scale_};
        }
        return out;
    }
    // 命令栏 底部: the command row is laid out where it would be (one row under
    // `row_top`), then its controls move down into the band above the status bar.
    const auto command_to_bottom = [&](ToolbarLayout& out, float row_top) {
        if (!CommandRowAtBottom()) return;
        const float dy = CommandToolbarRect(w).top - (row_top + BarHeightDip() * scale_);
        const auto move = [dy](D2D1_RECT_F& r) {
            if (r.right > r.left || r.bottom > r.top) { r.top += dy; r.bottom += dy; }
        };
        move(out.create);
        move(out.sort);
        move(out.filter);
        move(out.overflow);
        move(out.group);
        move(out.pin_label);
        for (auto& r : out.commands) move(r);
        for (auto& r : out.pins) move(r);
    };
    if (!TitleAddress()) {
        auto out = MakeToolbarLayout(right, scale_, title_bar_height_, margin_, create_width, left, filter_expand,
                                     search_hidden_ || EmbeddedPickerLayout() ? -1.0f : search_min_dip_, group_width, sort_width, filter_width, pin_count_,
                                     selection_span, pins, navigation_can_forward_, search_pref_dip_, BarHeightDip());
        command_to_bottom(out, title_bar_height_);
        if (!embedded_ && !TabStripShown()) {
            const float top = (title_bar_height_ - 32.0f * scale_) * 0.5f;
            const float x = std::max(title_brand_width_, 78.0f * scale_);
            out.tab_list = {x, top, x + kTabSwitcherDip * scale_, top + 32.0f * scale_};
        }
        if (EmbeddedPickerLayout()) {
            // Reuse the responsive controls, with the picker's 34-DIP fields
            // vertically centered in its 46-DIP navigation row.
            out.address.top += 2.0f * scale_;
            out.address_text.top += 2.0f * scale_;
            out.search.top += 2.0f * scale_;
            for (auto& nav : out.navigation) if (nav.right > nav.left) {
                nav.top += scale_;
                nav.bottom += scale_;
            }
            if (!search_hidden_) {
                // The picker has one fixed frame. Reserve its trailing action
                // in both the breadcrumb viewport and the pointer hit test.
                if (out.refresh_inside) {
                    out.address.right = out.address_text.right;
                    out.refresh_inside = false;
                }
                out.search = out.address;
                if (search_spans_address_) {
                    out.merged_search = true;
                } else {
                    const float width = (out.address.right - out.address.left) / scale_;
                    const float action = width >= 600 ? 186.0f : width >= 390 ? 122.0f : 36.0f;
                    out.search.left = (std::max)(out.address.left, out.address.right - action * scale_);
                    out.address_text.right = (std::max)(out.address.left, out.search.left - 4.0f * scale_);
                }
            }
        }
        return out;
    }
    // Command row directly under the title bar; address row centered in it,
    // stopping short of the settings button.
    // (2 DIP above centre, as before: the row starts 2 DIP into the title bar.)
    const float command_row_top = title_bar_height_ - (BarHeightDip() + 2.0f) * scale_;
    ToolbarLayout out = MakeToolbarLayout(right, scale_, command_row_top, margin_,
                                          create_width, left, filter_expand, 0.0f, group_width, sort_width,
                                          filter_width, pin_count_, selection_span, pins, true, 0.0f, BarHeightDip());
    const TitleChrome chrome = MakeTitleChrome(w, scale_, title_bar_height_, ui_chrome_.title_buttons, CaptionCellDip(glass_style_.Active() && !IsHighContrast()));
    const float row_top = (title_bar_height_ - 36.0f * scale_) * 0.5f - 4.0f * scale_;
    // After the brand: aligned with the sidebar (vertical tabs) or right after
    // the compact mark + name + toggle (地址栏并入标题栏).
    const float row_left = BrandAligned() ? TitleSidebarWidth(w) : std::max(title_brand_width_, 78.0f * scale_);
    const ToolbarLayout row = MakeToolbarLayout(chrome.windows_left - 4.0f * scale_, scale_, row_top,
                                                margin_, create_width, row_left, 0.0f, search_hidden_ ? -1.0f : search_min_dip_,
                                                0, 0, 0, 0, 0, {}, navigation_can_forward_, search_pref_dip_);
    out.navigation = row.navigation;
    out.address = row.address;
    out.search = row.search;
    out.address_text = row.address_text;
    if (!vertical_tabs_ && !TabStripShown()) {
        // Between the nav buttons and the address bar, the address giving way.
        const float shift = (kTabSwitcherDip + 4.0f) * scale_;
        const float top = (row.address.top + row.address.bottom) * 0.5f - 16.0f * scale_;
        out.tab_list = {row.address.left, top, row.address.left + kTabSwitcherDip * scale_, top + 32.0f * scale_};
        out.address.left = std::min(out.address.left + shift, out.address.right);
        out.address_text.left = std::min(out.address_text.left + shift, out.address_text.right);
    }
    out.navigation_tier = row.navigation_tier;
    out.refresh_inside = row.refresh_inside;
    out.merged_search = row.merged_search;
    command_to_bottom(out, command_row_top);  // the row was laid out from there
    return out;
}

// Drop-mode label ahead of the pinned apps: 10 + glyph 16 + 6 + text + 10 DIP.
float MainRenderer::ToolbarPinLabelWidth() const {
    if (pin_drop_label_.empty() || !compositor_ || !compositor_->SmallFormat()) return 0.0f;
    const float text = std::ceil(typography::MeasureLine(compositor_, compositor_->SmallFormat(), pin_drop_label_));
    return text + 42.0f * scale_;
}

ID2D1Bitmap* MainRenderer::AppIconBitmap(const common::MenuIconRef& pixels) {
    ID2D1DeviceContext* dc = compositor_ ? compositor_->Dc() : nullptr;
    if (!pixels || !pixels->Valid() || !dc) return nullptr;
    if (dc != app_icon_dc_) {   // new device: the old bitmaps belong to the lost one
        app_icon_bitmaps_.clear();
        app_icon_dc_ = dc;
    }
    for (const auto& entry : app_icon_bitmaps_)
        if (entry.pixels == pixels) return entry.bitmap.get();
    if (app_icon_bitmaps_.size() >= 32) app_icon_bitmaps_.clear();
    AppIconEntry entry;
    entry.pixels = pixels;
    const auto props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(pixels->width, pixels->height), pixels->bgra.data(),
                                pixels->width * 4u, props, &entry.bitmap)))
        entry.bitmap.reset();  // remembered as missing: no retry every frame
    app_icon_bitmaps_.push_back(std::move(entry));
    return app_icon_bitmaps_.back().bitmap.get();
}

float MainRenderer::TitleBrandWidth(const WindowViewModel& vm, float w) const {
    const float aligned = TitleSidebarWidth(w);
    title_brand_width_ = aligned;
    title_brand_name_ = true;
    if (BrandAligned() || embedded_ || !compositor_) return aligned;
    if (w < 360.0f*scale_) { title_brand_name_ = false; return title_brand_width_ = 54.0f*scale_; }
    const float logo = 78 * scale_; // 12 + 24 mark + 4 + 34 toggle + 4
    const bool rail = user_sidebar_collapsed_ || SidebarAutoCollapsed(w);
    if (rail) {
        title_brand_name_ = false;
        return title_brand_width_ = logo;
    }
    const auto* name = vm.window_identity && !vm.window_identity_name.empty() ? &vm.window_identity_name : nullptr;
    const float name_width = MeasureTextWidth(compositor_->DwriteFactory(), compositor_->HeaderFormat(),
        name ? *name : std::wstring(L"Pulse"));
    const float named = 88 * scale_ + (std::min)(name_width + (name ? 22 * scale_ : 0), 140 * scale_);
    // No tab strip to share the row with (地址栏并入标题栏): the name stays.
    if (!TabStripShown()) return title_brand_width_ = named;
    float natural = 0, minimum = 0, groups = 0;
    int count = 0;
    for (size_t i = 0; i < vm.tabs.size(); ++i) {
        const auto& tab = vm.tabs[i];
        if (tab.group >= 0 && (i == 0 || vm.tabs[i - 1].group != tab.group)) {
            float chip = 8 * scale_;
            if (tab.group < static_cast<int>(vm.tab_groups.size()) && !vm.tab_groups[tab.group].name.empty())
                chip = (std::min)(88 * scale_, MeasureTextWidth(compositor_->DwriteFactory(), compositor_->SmallFormat(),
                    vm.tab_groups[tab.group].name)) + 16 * scale_;
            groups += chip + 4 * scale_;
        }
        if (tab.hidden) continue;
        const float pinned_w = (vm.show_pinned_tab_names ? kTabPinnedNamedW : kTabPinnedW) * scale_;
        natural += tab.pinned ? pinned_w :
            ((60 + (tab.marker_rgb ? 12 : 0)) * scale_ + MeasureTextWidth(compositor_->DwriteFactory(), tab.active ? compositor_->TabActiveFormat() : compositor_->TabFormat(), tab.title));
        minimum += tab.pinned ? pinned_w : ((tab.active ? kTabActiveMinW : kTabMinW) * scale_);
        ++count;
    }
    natural += (std::max)(0, count - 1) * 2 * scale_ + groups;
    minimum += (std::max)(0, count - 1) * control_gap_ + groups;
    const float right = MakeTitleChrome(w, scale_, TitleControlsHeight(), ui_chrome_.title_buttons, CaptionCellDip(glass_style_.Active() && !IsHighContrast())).windows_left - (8 + 56 + 36) * scale_;

    if ((vm.tab_layout != 0 && natural <= right - named - margin_) || minimum <= right - named - margin_)
        return title_brand_width_ = named;
    title_brand_name_ = false;
    return title_brand_width_ = logo;
}

D2D1_RECT_F MainRenderer::SidebarToggleRect(float w) const {
    const float size = (!BrandAligned() && !embedded_ && w < 360.0f*scale_ ? 24.0f : 32.0f) * scale_;
    const float top = (TitleControlsHeight() - size) * 0.5f;
    if (!BrandAligned() && !embedded_ && title_brand_width_ > 0) {
        const float right = title_brand_width_ - 4 * scale_;
        return D2D1::RectF(right - size, top, right, top + size);
    }
    if (user_sidebar_collapsed_ || SidebarAutoCollapsed(w)) {
        const float left = (kSidebarRailWidthDip * scale_ - size) * 0.5f;
        return D2D1::RectF(left, top, left + size, top + size);
    }
    const float right = TitleSidebarWidth(w) - 8.0f * scale_ - (panel_cards_through_ ? 4.0f * scale_ : 0.0f);
    return D2D1::RectF(right - size, top, right, top + size);
}

// Dot and name sit where the product name is, after the mark: 6 dip padding,
// a 10 dip dot, 6 dip gap, the name, 6 dip padding; never under the sidebar
// toggle. Without room for that (the icon rail, a narrow sidebar) a dot sits
// on the lower right corner of the mark, or of the toggle where the toggle
// stands in for the mark.
MainRenderer::WindowIdentityGeometry MainRenderer::WindowIdentityLayout(const WindowViewModel& vm, float w) const {
    const float brand = TitleBrandWidth(vm, w);
    WindowIdentityGeometry g;
    if (!vm.window_identity || vm.window_identity_name.empty() || !compositor_) return g;
    const D2D1_RECT_F toggle = SidebarToggleRect(w);
    const bool has_toggle = toggle.right > toggle.left;
    const bool title_rail = user_sidebar_collapsed_ || SidebarAutoCollapsed(w);
    if (!(has_toggle && title_rail)) {
        const float left = (12.0f + 24.0f + 4.0f) * scale_;
        float limit = brand - 8.0f * scale_;
        if (has_toggle) limit = (std::min)(limit, toggle.left - 4.0f * scale_);
        const float text = MeasureLayoutText(compositor_, compositor_->DwriteFactory(), compositor_->HeaderFormat(),
                                             vm.window_identity_name);
        const float width = (std::min)(limit - left, 28.0f * scale_ + text);
        if (width >= 40.0f * scale_) {
            const float height = 28.0f * scale_;
            const float top = (TitleControlsHeight() - height) * 0.5f;
            g.hit = D2D1::RectF(left, top, left + width, top + height);
            g.dot_radius = 5.0f * scale_;
            g.dot = D2D1::Point2F(left + 6.0f * scale_ + g.dot_radius, top + height * 0.5f);
            return g;
        }
    }
    g.compact = true;
    g.dot_radius = 4.0f * scale_;
    if (has_toggle && title_rail && (BrandAligned() || embedded_)) {
        g.dot = D2D1::Point2F(toggle.right - 3.0f * scale_, toggle.bottom - 3.0f * scale_);
        const float reach = g.dot_radius + 3.0f * scale_;
        g.hit = D2D1::RectF(g.dot.x - reach, g.dot.y - reach, g.dot.x + reach, g.dot.y + reach);
    } else {
        const float mark = 24.0f * scale_;
        const float left = 12.0f * scale_;
        const float top = (TitleControlsHeight() - mark) * 0.5f;
        g.dot = D2D1::Point2F(left + mark - 2.0f * scale_, top + mark - 2.0f * scale_);
        const float pad = 4.0f * scale_;
        g.hit = D2D1::RectF(left - pad, top - pad, left + mark + pad, top + mark + pad);
    }
    return g;
}

D2D1_RECT_F MainRenderer::ToolbarRect(float w) const {
    return D2D1::RectF(ToolbarLeft(w), title_bar_height_, ToolbarRight(w), title_bar_height_ + toolbar_height_);
}

D2D1_RECT_F MainRenderer::CommandToolbarRect(float w) const {
    if (embedded_ || !ui_chrome_.command_row) return {};
    if (CommandRowAtBottom()) {
        const float bottom = frame_height_ - status_height_;
        return D2D1::RectF(ToolbarLeft(w), bottom - BarHeightDip() * scale_, ToolbarRight(w), bottom);
    }
    const float top = title_bar_height_ + (TitleAddress() ? 0.0f : BarHeightDip() * scale_);
    return D2D1::RectF(ToolbarLeft(w), top, ToolbarRight(w), top + BarHeightDip() * scale_);
}

D2D1_RECT_F MainRenderer::AddressBarRect(float w) const {
    return ToolbarLayoutAt(w,NewButtonWidthPx(ToolbarCompact(w))).address;
}
D2D1_RECT_F MainRenderer::SearchBarRect(float w) const {
    return ToolbarLayoutAt(w,NewButtonWidthPx(ToolbarCompact(w))).search;
}
D2D1_RECT_F MainRenderer::NewCommandRect(float w) const {
    return ToolbarLayoutAt(w,NewButtonWidthPx(ToolbarCompact(w))).create;
}
D2D1_RECT_F MainRenderer::SplitCommandRect(float w) const {
    return ToolbarLayoutAt(w,NewButtonWidthPx(ToolbarCompact(w))).commands[5];
}
D2D1_RECT_F MainRenderer::NewArrowRect(float w) const {
    return NewArrowSegment(NewCommandRect(w), ToolbarCompact(w));
}
// Split New button: the chevron segment is a fixed width at the right edge,
// centred on the chevron that Painter::DrawButton places 8 DIP from the edge.
D2D1_RECT_F MainRenderer::NewArrowSegment(const D2D1_RECT_F& create, bool compact) const {
    if (create.right <= create.left) return create;
    if (NewPrimary() == 2) return create;   // menu-only New: the whole button opens the menu
    float arrow = (compact ? 28.0f : 32.0f) * scale_;
    // Liquid glass: the SplitButton's drop half is a round bead as tall as the
    // button, plus half its 3-unit neck.
    if (glass_style_.Active() && !IsHighContrast())
        arrow = (create.bottom - create.top) * (1.0f + 1.5f / 36.0f);
    return D2D1::RectF(std::max(create.left, create.right - arrow), create.top, create.right, create.bottom);
}
float MainRenderer::NewButtonWidthPx(bool compact) const {
    // Compact: icon button + chevron segment at a fixed width, as before no text
    // measuring. The full button labels the folder action and adds a gap so the
    // label never runs into the segment divider.
    // Liquid glass split (not menu-only): a 36 DIP capsule, the neck and the bead.
    const float split_extra = glass_style_.Active() && !IsHighContrast() && NewPrimary() != 2 ? 12.0f : 0.0f;
    if (compact || !ui_chrome_.toolbar_labels) return (kCommandIconButtonDip + 28.0f + split_extra) * scale_;
    // .newbtn: 8 + icon 18 + 7 + label (13 semibold) + 10, then the 28 DIP chevron segment.
    IDWriteTextFormat* const label = compositor_ ? compositor_->TabActiveFormat() : nullptr;
    if (!label) return painter_.MeasureButtonWidth(NewButtonLabel(), NewButtonGlyph(), true) + 12.0f * scale_;
    // Menu-only 新建 ▾ (v7): no segment divider, so the chevron follows the label.
    const float tail = NewPrimary() == 2 ? 58.0f : 75.0f + split_extra * 0.5f;
    return std::ceil(typography::MeasureLine(compositor_, label, NewButtonLabel())) + tail * scale_;
}
std::wstring MainRenderer::NewButtonLabel() const {
    if (NewPrimary() == 2) return pulse::l10n::Get(pulse::l10n::StringId::New);
    if (NewPrimary() == 1 && new_last_text_) return pulse::l10n::Get(pulse::l10n::StringId::NewTextDocument);
    return pulse::l10n::Get(pulse::l10n::StringId::NewFolder);
}
const wchar_t* MainRenderer::NewButtonGlyph() const {
    if (NewPrimary() == 2) return L"\xE710";                       // Add
    if (NewPrimary() == 1 && new_last_text_) return L"\xE8A5";     // Document
    return kNewFolderGlyph;
}

namespace {
DeviceCrumbResolver g_device_crumbs = nullptr;
VfsCrumbResolver g_vfs_crumbs = nullptr;
}  // namespace

void SetDeviceCrumbResolver(DeviceCrumbResolver resolver) { g_device_crumbs = resolver; }
void SetVfsCrumbResolver(VfsCrumbResolver resolver) { g_vfs_crumbs = resolver; }

static void AppendVfsCrumbs(const std::wstring& path, std::vector<BreadcrumbSegment>& out) {
    const auto parsed = pulse::extensions::vfs::ParseVfsPath(path);
    if (!parsed) return;
    VfsCrumbInfo info;
    if (g_vfs_crumbs) info = g_vfs_crumbs(parsed->package_id, parsed->mount_id);

    BreadcrumbSegment root_seg;
    if (info.known && !info.display_name.empty()) {
        root_seg.text = info.display_name;
    } else {
        std::wstring wide_mount;
        if (!pulse::extensions::vfs::Utf8ToWideStrict(parsed->mount_id, wide_mount)) {
            wide_mount = L"VFS";
        }
        root_seg.text = std::move(wide_mount);
    }
    root_seg.path = pulse::extensions::vfs::FormatVfsPath(parsed->package_id, parsed->mount_id);
    out.push_back(std::move(root_seg));

    std::string walk_utf8;
    for (const auto& wseg : parsed->segments) {
        std::string seg_utf8;
        if (!pulse::extensions::vfs::WideToUtf8Strict(wseg, seg_utf8)) break;
        if (!walk_utf8.empty()) walk_utf8.push_back('/');
        walk_utf8.append(seg_utf8);
        BreadcrumbSegment seg;
        seg.text = wseg;
        seg.path = pulse::extensions::vfs::FormatVfsPath(parsed->package_id, parsed->mount_id, walk_utf8);
        out.push_back(std::move(seg));
    }
}

// 此电脑 › Xiaomi 14 › [内部存储] › DCIM › Camera. A one-storage phone skips the
// storage level: its name segment opens the storage, as This PC does.
static void AppendDeviceCrumbs(const std::wstring& path, std::vector<BreadcrumbSegment>& out) {
    BreadcrumbSegment pc;
    pc.text = pulse::l10n::Get(pulse::l10n::StringId::ThisPc);
    pc.path = L"";
    out.push_back(pc);
    const auto where = fs::ParseDevicePath(path);
    if (!where) return;
    DeviceCrumbInfo info;
    if (g_device_crumbs) info = g_device_crumbs(where->device);
    fs::DevicePath walk{where->device, L"", {}};
    BreadcrumbSegment device;
    device.text = info.known && !info.name.empty()
        ? info.name : std::wstring(pulse::l10n::Get(pulse::l10n::StringId::DeviceKindPhone));
    if (info.skips_storage && !where->storage.empty()) walk.storage = where->storage;
    device.path = fs::FormatDevicePath(walk);
    out.push_back(device);
    if (where->storage.empty()) return;
    walk.storage = where->storage;
    if (!info.skips_storage) {
        BreadcrumbSegment storage;
        storage.text = where->storage;
        storage.path = fs::FormatDevicePath(walk);
        out.push_back(storage);
    }
    for (const auto& part : where->parts) {
        walk.parts.push_back(part);
        BreadcrumbSegment seg;
        seg.text = part;
        seg.path = fs::FormatDevicePath(walk);
        out.push_back(seg);
    }
}

std::vector<BreadcrumbSegment> SplitBreadcrumb(const std::wstring& path) {
    std::vector<BreadcrumbSegment> out;
    std::wstring p = path;
    if (p.starts_with(L"\\\\?\\UNC\\")) p = L"\\\\" + p.substr(8);
    else if (p.starts_with(L"\\\\?\\")) p = p.substr(4);
    while (p.size() > 1 && p.back() == L'\\') p.pop_back();
    // The view model carries This PC as its display name (DisplayPath), not
    // "": kept as a folder name, clicking the crumb a second time opened
    // "C:\Program Files\Pulse\此电脑" relative to the working directory.
    if (p.empty() || p == pulse::l10n::Get(pulse::l10n::StringId::ThisPc)) {
        // Empty path = This PC: a single segment that navigates to "".
        BreadcrumbSegment seg;
        seg.text = pulse::l10n::Get(pulse::l10n::StringId::ThisPc);
        seg.path = L"";
        out.push_back(seg);
        return out;
    }
    std::wstring pulse_kind, pulse_rest;
    if (app::ParsePulsePath(p, &pulse_kind, &pulse_rest)) {
        if (pulse_kind == L"device") {
            AppendDeviceCrumbs(p, out);
            return out;
        }
        if (pulse_kind == L"vfs") {
            AppendVfsCrumbs(p, out);
            return out;
        }
        if (pulse_kind == L"recycle") {
            BreadcrumbSegment pc;
            pc.text = pulse::l10n::Get(pulse::l10n::StringId::ThisPc);
            pc.path = L"";
            out.push_back(pc);
            BreadcrumbSegment bin;
            bin.text = pulse::l10n::Get(pulse::l10n::StringId::RecycleBin);
            bin.path = L"pulse:recycle";
            out.push_back(bin);
            return out;
        }
        BreadcrumbSegment seg;
        seg.path = path;
        if (pulse_kind == L"search" || pulse_kind == L"saved-search")
            seg.text = pulse::l10n::Get(pulse::l10n::StringId::Search);
        else if (pulse_kind == L"starred")
            seg.text = pulse::l10n::Get(pulse::l10n::StringId::StarredItems);
        else if (pulse_kind == L"recent")
            seg.text = pulse::l10n::Get(pulse::l10n::StringId::Recent);
        else if (pulse_kind == L"settings")
            seg.text = pulse::l10n::Get(pulse::l10n::StringId::Settings);
        else if (pulse_kind == L"tag")
            seg.text = pulse_rest.empty()
                ? pulse::l10n::Get(pulse::l10n::StringId::Tag) : pulse_rest;
        else if (pulse_kind == L"tags")
            seg.text = pulse::l10n::Get(pulse::l10n::StringId::Tag);
        else
            seg.text = pulse_kind;
        out.push_back(seg);
        return out;
    }

    std::wstring prefix; // full path of the segments emitted so far
    size_t i = 0;
    if (const auto root = app::CloudRootForPath(path)) {
        prefix = root->path;
        i = prefix.size();
        BreadcrumbSegment seg;
        seg.text = root->label;
        seg.path = prefix;
        out.push_back(std::move(seg));
    } else if (p.size() >= 2 && p[1] == L':') {
        // Explorer-style: drives live under This PC.
        BreadcrumbSegment pc;
        pc.text = pulse::l10n::Get(pulse::l10n::StringId::ThisPc);
        pc.path = L"";
        out.push_back(pc);
        // Drive root, e.g. "C:\": single segment with the drive icon text.
        prefix = p.substr(0, 2);
        BreadcrumbSegment seg;
        seg.text = prefix;
        seg.path = prefix + L"\\";
        out.push_back(seg);
        i = 2;
        while (i < p.size() && p[i] == L'\\') ++i;
        prefix += L"\\";
    } else if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\') {
        // UNC: split the root into a server segment and a share segment.
        auto s3 = p.find(L'\\', 2);           // after server
        std::wstring server = (s3 == std::wstring::npos) ? p.substr(2)
                                                         : p.substr(2, s3 - 2);
        BreadcrumbSegment srv;
        srv.text = server;
        srv.path = L"\\\\" + server;
        out.push_back(srv);
        prefix = srv.path;
        if (s3 == std::wstring::npos) {
            i = p.size();
        } else {
            auto s4 = p.find(L'\\', s3 + 1);  // after share
            std::wstring share = (s4 == std::wstring::npos) ? p.substr(s3 + 1)
                                                            : p.substr(s3 + 1, s4 - s3 - 1);
            if (!share.empty()) {
                BreadcrumbSegment seg;
                seg.text = share;
                seg.path = prefix + L"\\" + share;
                out.push_back(seg);
                prefix = seg.path;
            }
            i = (s4 == std::wstring::npos) ? p.size() : s4 + 1;
        }
    }
    while (i <= p.size() && i < p.size()) {
        auto sep = p.find(L'\\', i);
        std::wstring part = (sep == std::wstring::npos) ? p.substr(i)
                                                        : p.substr(i, sep - i);
        if (!part.empty()) {
            if (!prefix.empty() && prefix.back() != L'\\') prefix += L'\\';
            prefix += part;
            BreadcrumbSegment seg;
            seg.text = part;
            seg.path = prefix;
            out.push_back(seg);
        }
        if (sep == std::wstring::npos) break;
        i = sep + 1;
    }
    return out;
}

namespace {
constexpr float kSuggestRowDip = 36.0f;
constexpr float kSuggestPadDip = 5.0f;
constexpr float kSuggestHeadDip = 24.0f;
}

D2D1_RECT_F MainRenderer::AddressSuggestionsRect(float w, size_t count) const {
    const D2D1_RECT_F addr = AddressBarRect(w);
    const float top = addr.bottom + 4.0f * scale_;
    const float h = (2.0f * kSuggestPadDip + kSuggestHeadDip + kSuggestRowDip * static_cast<float>(count)) * scale_;
    return D2D1::RectF(addr.left, top, addr.right, top + h);
}

int MainRenderer::AddressSuggestionAt(float w, size_t count, float x, float y) const {
    if (count == 0) return -1;
    const D2D1_RECT_F rc = AddressSuggestionsRect(w, count);
    if (x < rc.left || x >= rc.right || y < rc.top || y >= rc.bottom) return -1;
    const float rows_top = rc.top + (kSuggestPadDip + kSuggestHeadDip) * scale_;
    if (y < rows_top) return -2;  // the header
    const int row = static_cast<int>((y - rows_top) / (kSuggestRowDip * scale_));
    return row >= 0 && row < static_cast<int>(count) ? row : -2;  // -2: the card's padding
}

void MainRenderer::FinishFlyoutMaterials() {
#ifdef PULSE_WINDOW_GLASS
    if (live_glass_) live_glass_->FinishOverlays();
#endif
}

bool MainRenderer::DrawInFrameFlyout(const D2D1_RECT_F& card, float radius, Theme& theme, float opacity) {
#ifdef PULSE_WINDOW_GLASS
    // Post-scene hover cards and notifications share the same target before Present.
    // The scene's painter glass flag has already been restored at that point.
    const bool native = flyout_native_backdrop_ && live_glass_ && live_glass_->Attached();
    if (!flyout_settings_.menus || !compositor_) return false;
    // 玻璃控件开着时，窗口里的弹出面（排序 / 分组转盘、地址建议、悬停卡、通知）与菜单是同一种
    // 样子：LiquidGlassUI lg::Popup 的 pane 玻璃（60% 中性色、磨砂、细线、投影）。不再走
    // Pulse 自己的磨砂底板（暗色下近乎一块黑板）。
    if (glass_style_.Active() && !IsHighContrast()) {
        auto* dc = compositor_->Dc();
        const bool faded = opacity < 0.999f;
        if (faded) dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                        D2D1::IdentityMatrix(), (std::max)(0.0f, opacity)), nullptr);
        // 矮的（提示条、小药丸）用 Tooltip：同一种 pane 玻璃，不带菜单的大投影。
        const GlassWidget kind = card.bottom - card.top < 44.0f * scale_ ? GlassWidget::Tooltip : GlassWidget::Menu;
        const bool drawn = glass_style_.Widget(kind, card, {}, {}, radius);
        if (faded) dc->PopLayer();
        if (drawn) return true;
    }
    if (!flyout_backdrop_pixels_ && !native && !glass_style_.Active()) return false;
    // Popup policy reads Windows preferences and battery status; never poll those on every video frame.
    static thread_local ULONGLONG policy_due = 0;
    static thread_local bool allows_material = false;
    const ULONGLONG now = GetTickCount64();
    if (now >= policy_due) {
        allows_material = SystemAllowsPopupAcrylic();
        policy_due = now + 500;
    }
    if (!allows_material) return false;
    if (!flyout_backdrop_pixels_ && !native) {
        return glass_style_.Draw(GlassPart::Flyout, card, false, opacity);
    }
    auto* dc = compositor_->Dc();
    ComPtr<ID2D1Image> target;
    dc->GetTarget(&target);
    if (!target.get()) return false;
    if (!in_frame_flyout_) in_frame_flyout_ = std::make_shared<InFrameFlyoutGlass>();
    bool light = ThemeIsDark(theme);
    WindowGlassOverlay lens{};
    const WindowGlassSettings popup_settings = FrostedPopupGlassSettings(flyout_settings_);
    if (!in_frame_flyout_->Draw(dc, compositor_->GlassSourceDevice(), card, radius, scale_,
                                light, popup_settings, light, opacity, native ? &lens : nullptr)) return false;
    if (native) live_glass_->AddOverlay({lens.left, lens.top, lens.right, lens.bottom}, lens.radius, lens.opacity);
    auto metrics = glass_luma_grid_.SampleZonePx(card, frame_rect_, light);
    if (flyout_probe::painted) flyout_probe::painted(card);
    metrics.light_ink = light;
    theme = MakeGlassZoneTheme(theme, metrics, true, GlassZoneRole::SidebarCard);
    return true;
#else
    (void)card; (void)radius; (void)theme; (void)opacity;
    return false;
#endif
}

void MainRenderer::DrawAddressSuggestions(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                          const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    const size_t count = vm.address_suggestions.size();
    const D2D1_RECT_F card = AddressSuggestionsRect(rect.right - rect.left, count);
    auto surface = theme;
    const bool optical = DrawInFrameFlyout(card, theme.radius_flyout * scale_, surface);
    const auto pal = MakeSnackPalette(surface, IsHighContrast());
    if (!optical) DrawSnackPlate(dc, card, theme.radius_flyout * scale_, pal, scale_, IsHighContrast());
    const D2D1_COLOR_F saved_bg = text_background_;
    text_background_ = pal.plate;
    IDWriteTextFormat* fmt = compositor_->TextFormat();
    IDWriteTextFormat* small_fmt = compositor_->SmallFormat();
    const auto measure_small = [&](const std::wstring& t) {
        return MeasureLayoutText(compositor_, compositor_->DwriteFactory(), small_fmt, t);
    };
    const float row_h = kSuggestRowDip * scale_;
    const float rows_top = card.top + (kSuggestPadDip + kSuggestHeadDip) * scale_;
    if (!vm.address_suggestion_header.empty()) {
        // Header: 别名, or why a real subfolder leads.
        MakeBrush(dc, WithAlpha(pal.text_secondary, 0.85f), brText_);
        DrawTextRect(dc, small_fmt, brText_.get(), vm.address_suggestion_header,
                     card.left + 15.0f * scale_, card.top + kSuggestPadDip * scale_,
                     card.right - card.left - 30.0f * scale_, kSuggestHeadDip * scale_);
    }
    for (size_t i = 0; i < count; ++i) {
        const AddressSuggestionView& item = vm.address_suggestions[i];
        const float y = rows_top + row_h * static_cast<float>(i);
        const D2D1_RECT_F row = D2D1::RectF(card.left + 5.0f * scale_, y, card.right - 5.0f * scale_, y + row_h);
        if (static_cast<int>(i) == vm.address_suggestion_selected) {
            MakeBrush(dc, WithAlpha(theme.accent, 0.16f), brAccent_);
            FillRoundedRect(dc, brAccent_.get(), row.left, row.top, row.right - row.left, row_h, 6.0f * scale_);
        }
        if (item.real || !app::AliasStore::Instance().ShowMark()) {
            DrawIconText(row.left + 8.0f * scale_, y, 18.0f * scale_, row_h, kIconFolder, L"[]", theme.icon_folder, 0.95f);
        } else {
            // The alias mark leads: what matched is a name the user gave.
            const float m = kAliasMarkDip * scale_;
            const float mx = std::round(row.left + 10.0f * scale_);
            const float my = std::round(y + (row_h - m) * 0.5f);
            painter_.DrawAliasMark(D2D1::RectF(mx, my, mx + m, my + m));
        }
        float x = row.left + 34.0f * scale_;
        float right = row.right - 10.0f * scale_;
        if (!item.hint.empty()) {
            // Right-aligned hint: 子文件夹 / 按拼音匹配 · Enter 前往.
            const float hint_w = measure_small(item.hint) + 1.0f;
            if (hint_w < (right - x) * 0.45f) {
                MakeBrush(dc, WithAlpha(pal.text_secondary, 0.75f), brText_);
                DrawTextRect(dc, small_fmt, brText_.get(), item.hint, right - hint_w, y, hint_w, row_h);
                right -= hint_w + 12.0f * scale_;
            }
        }
        const float label_w = (std::min)(MeasureLayoutText(compositor_, compositor_->DwriteFactory(), fmt, item.label) + 1.0f,
                                         (std::max)(0.0f, (right - x) * 0.6f));
        MakeBrush(dc, pal.text, brText_);
        DrawTextRect(dc, fmt, brText_.get(), item.label, x, y, label_w, row_h);
        x += label_w + 10.0f * scale_;
        const float path_w = (std::max)(0.0f, right - x);
        if (path_w > 24.0f * scale_) {
            MakeBrush(dc, pal.text_secondary, brText_);
            DrawTextRect(dc, small_fmt, brText_.get(), FitEndEllipsis(item.path, path_w, measure_small),
                         x, y, path_w, row_h);
        }
    }
    text_background_ = saved_bg;
}

namespace {
constexpr float kTagSuggestRowDip = 30.0f;

struct TagSuggestionViewport {
    D2D1_RECT_F card{};
    size_t first = 0;
    size_t visible = 0;
};

TagSuggestionViewport LayoutTagSuggestions(const D2D1_RECT_F& anchor,
                                           float w, float h, float scale, size_t count, int selected) {
    const float margin = 8.0f * scale;
    const float gap = 4.0f * scale;
    const float pad = 2.0f * kSuggestPadDip * scale;
    const float row = kTagSuggestRowDip * scale;
    if (count == 0 || w <= 2.0f * margin || h <= 2.0f * margin || !(row > 0.0f))
        return {};
    const float width = (std::min)((std::max)(anchor.right - anchor.left, 240.0f * scale),
                                   w - 2.0f * margin);
    const float left = std::clamp(anchor.left, margin, (std::max)(margin, w - margin - width));
    const float below = std::clamp(anchor.bottom + gap, margin, h - margin);
    const float above = std::clamp(anchor.top - gap, margin, h - margin);
    const auto fit = [&](float space) {
        return (std::min)(count, static_cast<size_t>((std::max)(0.0f, (space - pad) / row)));
    };
    const size_t fits_down = fit(h - margin - below);
    const size_t fits_up = fit(above - margin);
    const bool opens_up = fits_up > fits_down;
    const size_t visible = opens_up ? fits_up : fits_down;
    if (visible == 0) return {};
    const float height = pad + row * static_cast<float>(visible);
    const float top = opens_up ? above - height : below;
    // If the client is too short for the whole list, keyboard focus scrolls it.
    const size_t active = (std::min)(count - 1, static_cast<size_t>((std::max)(0, selected)));
    const size_t first = active >= visible ? active - visible + 1 : 0;
    return {D2D1::RectF(left, top, left + width, top + height), first, visible};
}
}

int MainRenderer::FilterTagSuggestionAt(const D2D1_RECT_F& anchor, float w, float h, size_t count,
                                        int selected, float x, float y) const {
    const auto view = LayoutTagSuggestions(anchor, w, h, scale_, count, selected);
    const auto& rc = view.card;
    if (!view.visible || x < rc.left || x >= rc.right || y < rc.top || y >= rc.bottom) return -1;
    const float offset = y - rc.top - kSuggestPadDip * scale_;
    if (offset < 0.0f) return -2;
    const auto row = static_cast<size_t>(offset / (kTagSuggestRowDip * scale_));
    return row < view.visible ? static_cast<int>(view.first + row) : -2;
}

void MainRenderer::DrawFilterTagSuggestions(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                            const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    const auto view = LayoutTagSuggestions(vm.filter_tag_anchor, rect.right - rect.left,
                                           rect.bottom - rect.top, scale_, vm.filter_tag_suggestions.size(),
                                           vm.filter_tag_selected);
    if (view.visible == 0) return;
    const D2D1_RECT_F& card = view.card;
    auto surface = theme;
    const bool optical = DrawInFrameFlyout(card, theme.radius_flyout * scale_, surface);
    const auto pal = MakeSnackPalette(surface, IsHighContrast());
    if (!optical) DrawSnackPlate(dc, card, theme.radius_flyout * scale_, pal, scale_, IsHighContrast());
    const D2D1_COLOR_F saved_bg = text_background_;
    text_background_ = pal.plate;
    IDWriteTextFormat* fmt = compositor_->TextFormat();
    IDWriteTextFormat* small_fmt = compositor_->SmallFormat();
    const float row_h = kTagSuggestRowDip * scale_;
    for (size_t slot = 0; slot < view.visible; ++slot) {
        const size_t i = view.first + slot;
        const FilterTagSuggestionView& item = vm.filter_tag_suggestions[i];
        const float y = card.top + kSuggestPadDip * scale_ + row_h * static_cast<float>(slot);
        const D2D1_RECT_F row = D2D1::RectF(card.left + 5.0f * scale_, y, card.right - 5.0f * scale_, y + row_h);
        if (static_cast<int>(i) == vm.filter_tag_selected) {
            MakeBrush(dc, WithAlpha(theme.accent, 0.16f), brAccent_);
            FillRoundedRect(dc, brAccent_.get(), row.left, row.top, row.right - row.left, row_h, 6.0f * scale_);
        }
        const float dot = 5.0f * scale_;
        const float cx = row.left + 14.0f * scale_;
        const float cy = y + row_h * 0.5f;
        MakeBrush(dc, item.color, brAccent_);
        FillRoundedRect(dc, brAccent_.get(), cx - dot, cy - dot, dot * 2.0f, dot * 2.0f, dot);
        const std::wstring number = std::to_wstring(item.count);
        const float number_w = MeasureLayoutText(compositor_, compositor_->DwriteFactory(), small_fmt, number) + 1.0f;
        const float right = row.right - 10.0f * scale_;
        MakeBrush(dc, pal.text_secondary, brText_);
        DrawTextRect(dc, small_fmt, brText_.get(), number, right - number_w, y, number_w, row_h);
        const float x = row.left + 30.0f * scale_;
        MakeBrush(dc, pal.text, brText_);
        DrawTextRect(dc, fmt, brText_.get(), item.name, x, y, (std::max)(0.0f, right - number_w - 10.0f * scale_ - x), row_h);
    }
    text_background_ = saved_bg;
}

void MainRenderer::BreadcrumbLayout(const PaneViewModel& vm, float w,
                                    std::vector<BreadcrumbPlaced>& out, BreadcrumbStrip* strip) const {
    out.clear();
    if (strip) *strip = BreadcrumbStrip{};
    auto segments = SplitBreadcrumb(vm.is_query_search && vm.has_search_origin ? vm.search_origin : vm.path);
    // 别名: a folder on the way shows its alias; the click still goes to the real path.
    if (!app::AliasStore::Instance().Empty()) {
        for (auto& seg : segments) {
            if (seg.path.empty() || seg.path.starts_with(L"pulse:")) continue;
            if (std::wstring alias = app::AliasStore::Instance().Shown(seg.path); !alias.empty()) {
                seg.text = std::move(alias);
                seg.alias = app::AliasStore::Instance().ShowMark();   // the mark is optional
            }
        }
    }
    if (vm.is_query_search && vm.has_search_origin) {
        BreadcrumbSegment search;
        search.text = vm.search_crumb.empty() ? pulse::l10n::Get(pulse::l10n::StringId::Search) : vm.search_crumb;
        search.path = vm.path;
        segments.push_back(std::move(search));
    }
    // Details tree: a selected child row's folder continues the path in
    // faint segments; a click still navigates there.
    std::vector<BreadcrumbSegment> ghosts;
    const std::wstring& dir = vm.tree_selection_dir;
    const std::wstring& rel = vm.tree_selection_rel;
    if (!vm.is_query_search && !segments.empty() && !rel.empty() && dir.size() > rel.size() &&
        dir.ends_with(rel)) {
        const size_t dir_base = dir.size() - rel.size();
        size_t at = 0;
        while (at < rel.size()) {
            size_t next = rel.find(L'\\', at);
            if (next == std::wstring::npos) next = rel.size();
            BreadcrumbSegment seg;
            seg.text = rel.substr(at, next - at);
            seg.path = dir.substr(0, dir_base + next);
            if (!seg.text.empty()) ghosts.push_back(std::move(seg));
            at = next + 1;
        }
    }
    if (segments.empty()) return;
    D2D1_RECT_F addr = ToolbarLayoutAt(w, 0).address_text;
    // 标题式地址栏: the crumbs sit under the folder's title (DrawToolbar draws it).
    const bool title_style = AddressTitleStyle() && !EmbeddedPickerLayout();
    if (title_style) {
        const float h = addr.bottom - addr.top;
        addr.top += std::round(h * 0.55f) - 3.0f * scale_;
        addr.bottom += 2.0f * scale_;
    }
    const float segPad = 8.0f * scale_;
    const float chevronW = 14.0f * scale_;
    const float hint = FavoritesButtonShown() ? 28.0f * scale_ : 0.0f;   // the ★⌄ button
    const float avail = std::max(0.0f, addr.right - addr.left - 2 * margin_ - hint);

    IDWriteFactory2* dwrite = compositor_ ? compositor_->DwriteFactory() : nullptr;
    IDWriteTextFormat* fmt = compositor_
        ? (EmbeddedPickerLayout() ? compositor_->FileNameFormat()
           : title_style ? compositor_->SmallFormat() : compositor_->AddressFormat())
        : nullptr;
    IDWriteTextFormat* current_fmt = !EmbeddedPickerLayout() && !title_style ? AddressCurrentFormat() : fmt;

    const auto navigation = ToolbarLayoutAt(w, 0);
    const size_t keep = navigation.merged_search ? 1 : navigation.navigation_tier == NavigationTier::Narrow ? 2 : 0;
    if (keep && !segments.empty()) {
        const bool folded = segments.size() > keep;
        const size_t first = folded ? segments.size() - keep : 0;
        const float more_width = folded ? (std::min)(24 * scale_, avail) : 0;
        const size_t count = segments.size() - first;
        const float gaps = chevronW * static_cast<float>(count - 1 + (folded ? 1 : 0));
        const bool tail = !vm.is_query_search && (vm.path.empty() || !fs::IsVirtualPath(vm.path));
        float remaining = (std::max)(0.0f, avail - more_width - gaps - (tail ? chevronW : 0));
        float x = addr.left + margin_;
        if (folded) {
            BreadcrumbPlaced more;
            more.text = L"\u2026";
            more.path = vm.is_query_search && vm.has_search_origin ? vm.search_origin : vm.path;
            more.rc = {x, addr.top + 2 * scale_, x + more_width, addr.bottom - 2 * scale_};
            out.push_back(std::move(more));
            x += more_width + chevronW;
        }
        for (size_t i = first; i < segments.size(); ++i) {
            const bool current = i + 1 == segments.size();
            const float natural = MeasureTextWidth(dwrite, current ? current_fmt : fmt, segments[i].text) + segPad * 2 +
                (segments[i].alias ? kCrumbAliasMarkDip * scale_ : 0);
            const float cap = i + 1 < segments.size() ? remaining * 0.45f : remaining;
            const float item_width = (std::min)(natural, cap);
            BreadcrumbPlaced item;
            item.text = segments[i].text; item.path = segments[i].path; item.alias = segments[i].alias;
            item.current = current;
            item.rc = {x, addr.top + 2 * scale_, x + item_width, addr.bottom - 2 * scale_};
            out.push_back(std::move(item));
            remaining -= item_width; x += item_width + chevronW;
        }
        crumb_scroll_ = crumb_scroll_shown_ = 0;
        if (strip) {
            strip->view = {addr.left + margin_, addr.top, addr.left + margin_ + avail, addr.bottom};
            strip->width = avail;
        }
        return;
    }

    struct Measured { float w; };
    std::vector<float> widths(segments.size(), 0.0f);
    float total = 0.0f;
    for (size_t i = 0; i < segments.size(); ++i) {
        widths[i] = MeasureTextWidth(dwrite, i + 1 == segments.size() ? current_fmt : fmt, segments[i].text) +
                    segPad * 2 + (segments[i].alias ? kCrumbAliasMarkDip * scale_ : 0.0f);
        total += widths[i] + (i ? chevronW : 0.0f);
    }
    // The faint tail only shows when all of it fits next to the whole path.
    std::vector<float> ghost_widths(ghosts.size(), 0.0f);
    float ghost_total = 0.0f;
    for (size_t i = 0; i < ghosts.size(); ++i) {
        ghost_widths[i] = MeasureTextWidth(dwrite, fmt, ghosts[i].text) + segPad * 2;
        ghost_total += ghost_widths[i] + chevronW;
    }
    // The faint tail stays only when the current folder and all of it fit
    // in the bar together; otherwise it goes.
    {
        float rest = total;
        for (size_t lead = 0; rest + ghost_total > avail && lead + 1 < segments.size(); ++lead)
            rest -= widths[lead] + chevronW;
        if (ghosts.empty() || rest + ghost_total > avail) {
            ghosts.clear();
            ghost_total = 0.0f;
        }
    }
    // A path longer than the bar is one strip seen through the bar, resting
    // on its end; the wheel scrolls it toward the root (ScrollBreadcrumb).
    const std::wstring key = vm.is_query_search && vm.has_search_origin
        ? vm.search_origin + L"|" + vm.path : vm.path;
    if (key != crumb_scroll_key_) {
        crumb_scroll_key_ = key;
        crumb_scroll_ = crumb_scroll_shown_ = 0.0f;
    }
    const float view_left = addr.left + margin_;
    const bool trailing_arrow = !vm.is_query_search && (vm.path.empty() || !fs::IsVirtualPath(vm.path));
    const float width = total + ghost_total + (trailing_arrow ? chevronW : 0.0f);
    const float overflow = std::max(0.0f, width - avail);
    crumb_scroll_ = std::clamp(crumb_scroll_, 0.0f, overflow);
    const float offset = std::clamp(crumb_scroll_shown_, 0.0f, overflow);
    if (strip) {
        strip->view = D2D1::RectF(view_left, addr.top, view_left + avail, addr.bottom);
        strip->overflow = overflow;
        strip->offset = offset;
        strip->width = width;
    }

    float x = std::round(view_left - (overflow - offset));
    for (size_t i = 0; i < segments.size(); ++i) {
        if (i > 0) x += chevronW;
        BreadcrumbPlaced p;
        p.rc = D2D1::RectF(x, addr.top + 2 * scale_, x + widths[i], addr.bottom - 2 * scale_);
        p.text = segments[i].text;
        p.path = segments[i].path;
        p.alias = segments[i].alias;
        p.current = i + 1 == segments.size();
        out.push_back(p);
        x += widths[i];
    }
    for (size_t i = 0; i < ghosts.size(); ++i) {
        x += chevronW;
        BreadcrumbPlaced p;
        p.rc = D2D1::RectF(x, addr.top + 2 * scale_, x + ghost_widths[i], addr.bottom - 2 * scale_);
        p.text = std::move(ghosts[i].text);
        p.path = std::move(ghosts[i].path);
        p.ghost = true;
        out.push_back(std::move(p));
        x += ghost_widths[i];
    }
}

bool MainRenderer::ScrollBreadcrumb(const WindowViewModel& vm, float window_w, float x, float y, float steps) {
    if (vm.address_editing || vm.address_searching || steps == 0.0f) return false;
    std::vector<BreadcrumbPlaced> placed;
    BreadcrumbStrip strip;
    BreadcrumbLayout(vm.pane, window_w, placed, &strip);
    const D2D1_RECT_F addr = AddressBarRect(window_w);
    if (strip.overflow <= 0.0f || x < addr.left || x >= strip.view.right || y < addr.top || y >= addr.bottom)
        return false;
    // About one segment a notch; a precision touchpad sends fractions.
    crumb_scroll_ = std::clamp(crumb_scroll_ + steps * 72.0f * scale_, 0.0f, strip.overflow);
    crumb_hover_left_ = 0;
    if (!motion::SystemAnimationsEnabled() || IsHighContrast()) crumb_scroll_shown_ = crumb_scroll_;
    return true;
}

bool MainRenderer::DragScrollBreadcrumb(const WindowViewModel& vm, float window_w, float x) {
    if (vm.address_editing || vm.address_searching) return false;
    std::vector<BreadcrumbPlaced> placed;
    BreadcrumbStrip strip;
    BreadcrumbLayout(vm.pane, window_w, placed, &strip);
    if (strip.overflow <= 0.0f) return false;
    const float zone = 28.0f * scale_;
    float dir = 0.0f;
    if (x < strip.view.left + zone && crumb_scroll_ < strip.overflow) dir = 1.0f;
    else if (x >= strip.view.right - zone && x < strip.view.right && crumb_scroll_ > 0.0f) dir = -1.0f;
    const uint64_t now = GetTickCount64();
    if (dir == 0.0f || now - crumb_drag_tick_ < 90) return false;
    crumb_drag_tick_ = now;
    crumb_scroll_ = std::clamp(crumb_scroll_ + dir * 36.0f * scale_, 0.0f, strip.overflow);
    crumb_hover_left_ = 0;
    if (!motion::SystemAnimationsEnabled() || IsHighContrast()) crumb_scroll_shown_ = crumb_scroll_;
    return true;
}

bool MainRenderer::SettleBreadcrumbScroll(uint64_t now_ms) {
    if (crumb_scroll_ <= 0.0f || crumb_hover_left_ == 0 || now_ms - crumb_hover_left_ < 1500) return false;
    crumb_scroll_ = 0.0f;
    crumb_hover_left_ = 0;
    if (!motion::SystemAnimationsEnabled() || IsHighContrast()) crumb_scroll_shown_ = 0.0f;
    return true;
}
void MainRenderer::DrawTextRect(ID2D1DeviceContext* dc, IDWriteTextFormat* fmt,
    ID2D1SolidColorBrush* br, std::wstring_view text, float x, float y, float w, float h,
    D2D1_DRAW_TEXT_OPTIONS opts) {
    D2D1_RECT_F rc = typography::SnapVerticalBounds(D2D1::RectF(x, y, x + w, y + h));
    if (compositor_ && DrawLegacyIcon(dc, compositor_->DwriteFactory(), text, rc, br, fmt->GetFontSize())) return;
    if (!IsHighContrast() && painter_.GlassMode() && br && !text.empty()) {
        const bool is_pua_icon = text.size() == 1 && text[0] >= 0xE000 && text[0] <= 0xF8FF;
        if (!is_pua_icon) {
            const D2D1_COLOR_F ink = br->GetColor();
            if (ink.a >= 0.35f) {
                const bool light_ink = GlassPerceivedLuma(ink) > 0.55f;
                const auto prot = MakeGlassTextProtection(light_ink, painter_.GlassVeilAlpha(), true);
                if (prot.active) {
                    D2D1_COLOR_F sh = prot.color;
                    sh.a *= std::clamp(ink.a, 0.0f, 1.0f);
                    if (sh.a >= 0.015f) {
                        const float dy = GlassShadowOffsetPx(prot.offset_y_dip, scale_);
                        const D2D1_RECT_F s_rc = D2D1::RectF(rc.left, rc.top + dy, rc.right, rc.bottom + dy);
                        if (!compositor_ || dc != compositor_->Dc() ||
                            !compositor_->DrawLumaText(text, fmt, s_rc, sh, text_background_, fmt->GetTextAlignment())) {
                            MakeBrush(dc, sh, brGlassTextShadow_);
                            if (brGlassTextShadow_.get()) {
                                dc->DrawText(text.data(), static_cast<UINT32>(text.size()), fmt, &s_rc,
                                             brGlassTextShadow_.get(), opts, DWRITE_MEASURING_MODE_NATURAL);
                            }
                        }
                    }
                }
            }
        }
    }
    if (!IsHighContrast() && compositor_ && br && compositor_->DrawLumaText(
            text, fmt, rc, br->GetColor(), text_background_, fmt->GetTextAlignment())) {
        return;
    }
    // 保留矩形、格式和绘制选项，让文本通道拒绝后仍使用布局通道。
    if (compositor_ && dc == compositor_->Dc() &&
        DrawAutoTextLayout(compositor_, fmt, br, text, rc, opts)) return;
    dc->DrawText(text.data(), (UINT32)text.size(), fmt, &rc, br, opts, DWRITE_MEASURING_MODE_NATURAL);
}
void MainRenderer::DrawGlassTextEndEllipsis(IDWriteTextFormat* fmt,
    ID2D1SolidColorBrush* br, const std::wstring& text,
    float x, float y, float w, float h) {
    if (!compositor_ || !compositor_->Dc() || !fmt || !br || text.empty() || w <= 1.0f || h <= 0.0f) return;
    if (!IsHighContrast() && painter_.GlassMode()) {
        const bool is_pua_icon = text.size() == 1 && text[0] >= 0xE000 && text[0] <= 0xF8FF;
        if (!is_pua_icon) {
            const D2D1_COLOR_F ink = br->GetColor();
            if (ink.a >= 0.35f) {
                const bool light_ink = GlassPerceivedLuma(ink) > 0.55f;
                const auto prot = MakeGlassTextProtection(light_ink, painter_.GlassVeilAlpha(), true);
                if (prot.active) {
                    D2D1_COLOR_F sh = prot.color;
                    sh.a *= std::clamp(ink.a, 0.0f, 1.0f);
                    if (sh.a >= 0.015f) {
                        const float dy = GlassShadowOffsetPx(prot.offset_y_dip, scale_);
                        const bool luma_drawn =
                            fmt->GetParagraphAlignment() == DWRITE_PARAGRAPH_ALIGNMENT_CENTER &&
                            compositor_->DrawLumaText(text, fmt, D2D1::RectF(x, y + dy, x + w, y + dy + h),
                                                      sh, text_background_, fmt->GetTextAlignment());
                        if (!luma_drawn) {
                            ID2D1DeviceContext* dc = compositor_->Dc();
                            MakeBrush(dc, sh, brGlassTextShadow_);
                            if (brGlassTextShadow_.get()) {
                                DrawTextEndEllipsis(compositor_, fmt, brGlassTextShadow_.get(),
                                                    text, x, y + dy, w, h);
                            }
                        }
                    }
                }
            }
        }
    }
    DrawTextEndEllipsis(compositor_, fmt, br, text, x, y, w, h);
}

namespace {
// `base` in semibold (same family, size, locale and alignment); null on failure.
ComPtr<IDWriteTextFormat> SemiboldCopy(IDWriteFactory* factory, IDWriteTextFormat* base) {
    ComPtr<IDWriteTextFormat> out;
    wchar_t family[128]{};
    wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
    if (!factory || !base || FAILED(base->GetFontFamilyName(family, ARRAYSIZE(family))) ||
        FAILED(base->GetLocaleName(locale, ARRAYSIZE(locale))) ||
        FAILED(factory->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, base->GetFontStyle(),
                                         base->GetFontStretch(), base->GetFontSize(), locale, &out)) || !out.get())
        return {};
    out->SetTextAlignment(base->GetTextAlignment());
    out->SetParagraphAlignment(base->GetParagraphAlignment());
    out->SetWordWrapping(base->GetWordWrapping());
    return out;
}
}  // namespace

IDWriteTextFormat* MainRenderer::AddressCurrentFormat() const {
    IDWriteTextFormat* base = compositor_ ? compositor_->AddressFormat() : nullptr;
    if (!base) return nullptr;
    if (address_current_base_ != base || !address_current_format_.get()) {
        address_current_format_ = SemiboldCopy(compositor_->DwriteFactory(), base);
        address_current_base_ = base;
    }
    return address_current_format_.get() ? address_current_format_.get() : base;
}

IDWriteTextFormat* MainRenderer::FileNameSemiboldFormat() const {
    IDWriteTextFormat* base = compositor_ ? compositor_->FileNameFormat() : nullptr;
    if (!base) return nullptr;
    if (file_name_semibold_base_ != base || !file_name_semibold_.get()) {
        file_name_semibold_ = SemiboldCopy(compositor_->DwriteFactory(), base);
        file_name_semibold_base_ = base;
    }
    return file_name_semibold_.get() ? file_name_semibold_.get() : base;
}

IDWriteTextFormat* MainRenderer::AddressTitleFormat() {
    if (!compositor_ || !compositor_->DwriteFactory()) return nullptr;
    if (!address_title_format_.get() || address_title_scale_ != scale_) {
        address_title_format_.reset();
        address_title_scale_ = scale_;
        typography::CreateTextFormat(compositor_->DwriteFactory(),
            {typography::FontRole::Display, 17.0f * scale_, DWRITE_FONT_WEIGHT_SEMI_BOLD}, &address_title_format_);
        if (address_title_format_.get()) {
            address_title_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            address_title_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }
    return address_title_format_.get();
}

void MainRenderer::DrawPanelCards(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_ ? compositor_->Dc() : nullptr;
    if (!dc) return;
    const float w = rect.right, h = rect.bottom;
    const float radius = theme.radius_control * scale_;
    const D2D1_COLOR_F fill = WithAlpha(theme.surface_card, card_alpha_);
    // On a dark wallpaper the theme's card stroke all but vanishes: a faint
    // white rim keeps each card's edge (效果图 v3 .fp --edge).
    const D2D1_COLOR_F frame = vm.dark && !IsHighContrast() ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)
                                                            : CardFrameColor(theme, vm.dark, card_alpha_);
    // The list draws its own card (DrawPane) with the same fill and radius.
    const auto card = [&](D2D1_RECT_F r, bool outline) {
        if (r.right - r.left < 2.0f * radius || r.bottom - r.top < 2.0f * radius) return;
        MakeBrush(dc, fill, brBg_);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brBg_.get());
        if (!outline) return;
        const float half = 0.5f * scale_;
        MakeBrush(dc, frame, brBg_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + half, r.top + half, r.right - half, r.bottom - half),
                                                   radius - half, radius - half), brBg_.get(), scale_);
    };
    // The sidebar: from the window top when it runs through the title bar.
    if (!SidebarUndocked() && !SidebarPeekVisible(w)) {
        const D2D1_RECT_F sb = SidebarRect(w, h);
        // The icon rail is too narrow to lose a whole gap at its outer edge.
        const float outer = user_sidebar_collapsed_ || SidebarAutoCollapsed(w) ? 3.0f * scale_ : gap_;
        D2D1_RECT_F c = SidebarOnRight() ? D2D1::RectF(sb.left, sb.top, sb.right - outer, sb.bottom)
                                         : D2D1::RectF(sb.left + outer, sb.top, sb.right, sb.bottom);
        if (SidebarFullHeight() && BrandAligned()) c.top = rect.top + gap_;
        card(c, true);
    }
    // The address (and command / favorites) rows, lined up with the panes.
    if (toolbar_height_ > 0.0f) {
        const D2D1_RECT_F tb = ToolbarRect(w);
        card(D2D1::RectF(tb.left + gap_, tb.top, tb.right - gap_, tb.bottom), true);
    }
    // The details card (it shared the sheet before; its own outline stays on top).
    if (vm.details_visible) card(DetailsPanelRect(w, h), true);
}

void MainRenderer::ApplyZoneSurface(const Theme& theme, bool glass_active, float veil_alpha) {
    UpdateBrushes(theme);
    text_background_ = theme.bg;
    const bool hc = IsHighContrast();
    painter_.BeginFrame(theme, hc);
    painter_.SetGlassMode(glass_active && !hc, veil_alpha);
}
D2D1_COLOR_F MainRenderer::GlassPaneTitleInk(D2D1_RECT_F area, bool dark, D2D1_COLOR_F fallback) {
    if (glass_backdrop_active_ && frame_rect_.right > frame_rect_.left && frame_rect_.bottom > frame_rect_.top) {
        const auto m = glass_luma_grid_.SampleZonePx(area, frame_rect_, dark, GlassZoneId::PaneHeader);
        return m.light_ink ? D2D1::ColorF(0.973f, 0.980f, 0.996f, 0.98f)
                           : D2D1::ColorF(0.043f, 0.059f, 0.086f, 0.96f);
    }
    return fallback;
}
void MainRenderer::UpdateBrushes(const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    MakeBrush(dc, theme.bg, brBg_);
    MakeBrush(dc, theme.text, brText_);
    MakeBrush(dc, theme.text_secondary, brTextSecondary_);
    MakeBrush(dc, theme.text_disabled, brTextDisabled_);
    MakeBrush(dc, theme.fill_hover, brFillHover_);
    MakeBrush(dc, theme.fill_pressed, brFillPressed_);
    MakeBrush(dc, theme.fill_selected, brFillSelected_);
    MakeBrush(dc, theme.fill_input, brFillInput_);
    MakeBrush(dc, theme.stroke_card, brStrokeCard_);
    MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
    MakeBrush(dc, theme.accent, brAccent_);
    MakeBrush(dc, theme.accent_hover, brAccentHover_);
    MakeBrush(dc, theme.accent_text, brAccentText_);
    MakeBrush(dc, theme.danger, brDanger_);
    MakeBrush(dc, theme.danger_hover, brDangerHover_);
    MakeBrush(dc, theme.scrollbar_thumb, brScrollbar_);
    MakeBrush(dc, theme.icon_folder, brIconFolder_);
    MakeBrush(dc, theme.icon_file, brIconFile_);
    MakeBrush(dc, theme.fps_bg, brFpsBg_);
    MakeBrush(dc, theme.fps_text, brFpsText_);
}

void MainRenderer::DrawTooltip(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_ ? compositor_->Dc() : nullptr;
    if (!dc || vm.tooltip_text.empty()) return;
    IDWriteTextFormat* fmt = compositor_->SmallFormat();
    // Multi-line tooltips ("\n"): one row per line, widest line sets the width.
    std::vector<std::wstring> tip_lines;
    for (size_t start = 0;;) {
        const size_t nl = vm.tooltip_text.find(L'\n', start);
        tip_lines.push_back(vm.tooltip_text.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start));
        if (nl == std::wstring::npos || tip_lines.size() >= 6) break;
        start = nl + 1;
    }
    float tw = 0.0f;
    for (const auto& line : tip_lines)
        tw = std::max(tw, MeasureLayoutText(compositor_, compositor_->DwriteFactory(), fmt, line));
    const float bw = std::min(tw + 28.0f * scale_, rect.right - 16.0f * scale_);
    const float line_h = 18.0f * scale_;
    const float bh = tip_lines.size() > 1
        ? 10.0f * scale_ + line_h * static_cast<float>(tip_lines.size()) : 28.0f * scale_;
    const float bx = std::clamp(vm.tooltip_x + 12.0f * scale_, 8.0f * scale_,
        std::max(8.0f * scale_, rect.right - bw - 8.0f * scale_));
    float tipY = vm.hover_region == HitTestResult::StatusBarCancelSearch
        ? rect.bottom - status_height_ - bh - 8.0f * scale_ : vm.tooltip_y + 18.0f * scale_;
    if (vm.hover_region == HitTestResult::RowFolderSize && tipY + bh > rect.bottom - 8.0f * scale_ &&
        vm.tooltip_y - bh - 18.0f * scale_ >= 8.0f * scale_)
        tipY = vm.tooltip_y - bh - 18.0f * scale_;
    const float by = std::clamp(tipY, 8.0f * scale_,
        std::max(8.0f * scale_, rect.bottom - bh - 8.0f * scale_));
    const D2D1_RECT_F tipRc = D2D1::RectF(bx, by, bx + bw, by + bh);
    // 画廊式提示：单行是胶囊，多行是 12 DIP 圆角。
    const float tip_round = tip_lines.size() > 1 ? 12.0f * scale_ : bh * 0.5f;
    const bool tip_glass = glass_backdrop_active_ && !IsHighContrast();
    Theme tip_theme = theme;
    // A successful optical plate draws its own antialiased rim.
    if (tip_glass && !DrawInFrameFlyout(tipRc, tip_round, tip_theme)) {
        const auto tip_m = glass_luma_grid_.SampleZonePx(
            tipRc, frame_rect_, vm.dark, GlassZoneId::FloatingPill, 0.56f, 0.84f);
        tip_theme = MakeGlassZoneTheme(theme, tip_m, true, GlassZoneRole::SidebarCard);
        const bool tip_dark = ThemeIsDark(tip_theme);
        const float tip_r = tip_round;
        DrawFlyoutShadow(dc, tipRc, tip_r, scale_, tip_dark);
        MakeBrush(dc, tip_theme.surface_flyout, brFillHover_);
        FillRoundedRect(dc, brFillHover_.get(), bx, by, bw, bh, tip_r);
        MakeBrush(dc, tip_theme.stroke_card, brStrokeCard_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(tipRc, tip_r, tip_r),
                                 brStrokeCard_.get(), 1.0f);
    } else if (!tip_glass) {
        if (!IsHighContrast()) DrawFlyoutShadow(dc, tipRc, tip_round, scale_, vm.dark);
        MakeBrush(dc, theme.surface_flyout, brFillHover_);
        FillRoundedRect(dc, brFillHover_.get(), bx, by, bw, bh, tip_round);
        MakeBrush(dc, theme.stroke_card, brStrokeCard_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(tipRc, tip_round, tip_round),
            brStrokeCard_.get(), 1.0f);
    }
    MakeBrush(dc, tip_theme.text, brText_);
    const D2D1_COLOR_F saved_tip_bg = text_background_;
    text_background_ = BlendOver(tip_theme.surface_flyout, tip_theme.bg);
    if (tip_lines.size() > 1) {
        for (size_t li = 0; li < tip_lines.size(); ++li)
            DrawTextRect(dc, fmt, brText_.get(), tip_lines[li], bx + 14.0f * scale_,
                by + 5.0f * scale_ + line_h * static_cast<float>(li), bw - 28.0f * scale_, line_h);
    } else {
        DrawTextRect(dc, fmt, brText_.get(), vm.tooltip_text,
            bx + 14.0f * scale_, by, bw - 28.0f * scale_, bh);
    }
    text_background_ = saved_tip_bg;
    if (tip_glass) {
        MakeBrush(dc, theme.text, brText_);
        MakeBrush(dc, theme.stroke_card, brStrokeCard_);
    }
}

// MainRenderer::icon_tone_colors_ holds one colour per tone.
static_assert(static_cast<size_t>(command_icons::Tone::Count) == 8);
void MainRenderer::DrawIconText(float x, float y, float w, float h,
    const std::wstring& glyph, const std::wstring& fallback,
    const D2D1_COLOR_F& color, float size_factor) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    if (glyph.starts_with(L"icon:")) {
        const auto bounds = command_icons::CenteredBounds(D2D1::RectF(x, y, x + w, y + h),
                                                          icon_box_dip_ * scale_ * size_factor);
        const float st = icon_stroke_px_ > 0.0f ? icon_stroke_px_ : 1.4f * scale_;
        if (DrawExtensionIconGlyph(dc, glyph, bounds, color, nullptr, st)) return;
    }
    const auto command = command_icons::FromGlyph(glyph);
    if (command != command_icons::Icon::None) {
        if (!paneHeaderStroke_.get()) command_icons::CreateStrokeStyle(dc, &paneHeaderStroke_);
        MakeBrush(dc, color, brText_);
        auto bounds = command_icons::CenteredBounds(D2D1::RectF(x, y, x + w, y + h),
                                                     icon_box_dip_ * scale_ * size_factor);
        float width = command_icons::kStroke;
        if (icon_stroke_px_ > 0.0f) {
            // Toolbar: the same line weight at every size (chevrons and x a
            // touch lighter), drawn from a whole pixel so no icon is softer.
            const float side = bounds.right - bounds.left;
            if (side > 0.0f) {
                const float px = side < 15.0f * scale_ ? icon_stroke_px_ * 0.86f : icon_stroke_px_;
                width = px * command_icons::kCanvas / side;
                bounds.left = std::round(bounds.left);
                bounds.top = std::round(bounds.top);
                bounds.right = bounds.left + side;
                bounds.bottom = bounds.top + side;
            }
        }
        const auto tone = icon_tones_ && !IsHighContrast() ? command_icons::ToneOf(command)
                                                           : command_icons::Tone::None;
        ID2D1Brush* accent = nullptr;
        if (tone != command_icons::Tone::None) {
            MakeBrush(dc, icon_tone_colors_[static_cast<size_t>(tone)], brIconTone_);
            accent = brIconTone_.get();
        }
        if (painter_.GlassMode() && !IsHighContrast() && color.a >= 0.35f) {
            const auto prot = MakeGlassTextProtection(
                GlassPerceivedLuma(color) > 0.55f, painter_.GlassVeilAlpha(), true);
            if (prot.active) {
                D2D1_COLOR_F sh = prot.color;
                sh.a *= std::clamp(color.a, 0.0f, 1.0f);
                if (sh.a >= 0.015f) {
                    const float dy = prot.offset_y_dip * scale_;
                    const D2D1_RECT_F sh_bounds = D2D1::RectF(
                        bounds.left, bounds.top + dy, bounds.right, bounds.bottom + dy);
                    MakeBrush(dc, sh, brGlassTextShadow_);
                    if (brGlassTextShadow_.get()) {
                        command_icons::DrawTwoTone(
                            dc, brGlassTextShadow_.get(), nullptr, paneHeaderStroke_.get(),
                            command, sh_bounds, 1.0f, width);
                    }
                }
            }
        }
        if (command_icons::DrawTwoTone(dc, brText_.get(), accent, paneHeaderStroke_.get(), command, bounds, 1.0f, width))
            return;
    }
    IDWriteTextFormat* iconFmt = compositor_->IconFormat();
    std::wstring txt = glyph;
    IDWriteTextFormat* fmt = iconFmt;
    if (!fmt) {
        fmt = compositor_->TextFormat();
        txt = fallback;
    }
    if (iconFmt && size_factor != 1.0f) {
        const int key = static_cast<int>(std::lround(size_factor * 1000.0f));
        auto cached = sized_icon_formats_.find(key);
        if (cached == sized_icon_formats_.end()) {
            ComPtr<IDWriteTextFormat> created;
            const float size = 16.0f * scale_ * size_factor;
            typography::CreateTextFormat(compositor_->DwriteFactory(),
                {typography::FontRole::Icon, size}, &created);
            if (created.get()) {
                created->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                created->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                cached = sized_icon_formats_.emplace(key, std::move(created)).first;
            }
        }
        if (cached != sized_icon_formats_.end()) fmt = cached->second.get();
    }
    MakeBrush(dc, color, brText_);
    DrawTextRect(dc, fmt, brText_.get(), txt, x, y, w, h);
}

void MainRenderer::DrawButton(const D2D1_RECT_F& rc, const Theme& theme, const D2D1_COLOR_F& bg,
    const std::wstring& glyph, const std::wstring& fallback,
    const D2D1_COLOR_F& fg, bool /*round_right*/, bool /*round_left*/, float size_factor) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    // 玻璃模式：标题栏 / 标签栏的图标钮是画廊的安静钮——平时没有底，悬停时一滴玻璃从中心
    // 凝出并带回弹，移开时缩回消失（所以没悬停时也要交给玻璃控件，让它把收回演完）。
    // 选中（设置 / 托盘打开）是一层强调色淡底的常驻珠。
    const bool hover_fill = bg.a > 0.0f && bg.r == theme.fill_hover.r && bg.g == theme.fill_hover.g &&
                            bg.b == theme.fill_hover.b && bg.a == theme.fill_hover.a;
    fluent::ControlState glass_state;
    glass_state.enabled = true;
    glass_state.hovered = hover_fill;
    glass_state.selected = bg.a > 0.0f && !hover_fill;
    if (glass_style_.Active() && glass_style_.Widget(GlassWidget::Quiet, rc, glass_state,
                                                     hover_fill ? D2D1_COLOR_F{} : bg)) {
    } else if (bg.a > 0.0f) {
        MakeBrush(dc, bg, brFillHover_);
        float r = theme.radius_control * scale_;
        FillRoundedRect(dc, brFillHover_.get(), rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, r);
    }
    DrawIconText(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, glyph, fallback, fg,
        size_factor);
}

namespace {
void UnionInto(D2D1_RECT_F& r, bool& any, const D2D1_RECT_F& a) {
    if (a.right <= a.left || a.bottom <= a.top) return;
    if (!any) {
        r = a;
        any = true;
        return;
    }
    r.left = std::min(r.left, a.left);
    r.top = std::min(r.top, a.top);
    r.right = std::max(r.right, a.right);
    r.bottom = std::max(r.bottom, a.bottom);
}
} // namespace

bool MainRenderer::OverlayUp(const WindowViewModel& vm) const {
    // Everything the tail of Render floats over the window, and the hover card.
    // Marquee box drags are handled by PartialRedrawSafe / MarqueePartialDamage.
    return vm.settings_open || vm.content_drop || vm.drag_ghost.on ||
           !vm.drag_badge.empty() || vm.change_popover.visible ||
           (vm.address_editing && !vm.address_suggestions.empty()) ||
           !vm.filter_tag_suggestions.empty() || vm.teach.visible || !vm.tooltip_text.empty() ||
           group_wheel_.Visible() || window_overview_.IsOpen() || window_switcher_.IsOpen() || tab_mru_.IsOpen() ||
           ai_panel_.FloatingVisible() ||
           caret_due_ms_ != 0 || hover_frame_ms_ != 0 ||
           hover_card_rect_.right > hover_card_rect_.left;
}

bool MainRenderer::NonHoverMotionActive() const {
    // TickMotion without the list hover plates.
    const uint64_t m = motion::NowMs();
    const ULONGLONG now = GetTickCount64();
    // The size label can expire between frames. Until a full frame has
    // erased the last visible label, row-only damage would leave it behind.
    for (const auto& header : header_size_motion_)
        if (header.dip > 0.0f && motion_now_ < header.label_until) return true;
    if (sidebar_pill_.Active(m) || settings_nav_pill_.Active(m) || settings_nav_hover_.Active(m) ||
        collapse_anim_ || details_anim_ || ai_panel_.Animating() || ai_panel_.WantsDecorFrame())
        return true;
    for (const auto& motion : list_shift_) if (motion.Active(m)) return true;
    for (const auto& motion : view_morph_) if (motion.Active(m)) return true;
    for (const auto& motion : link_pill_motion_) if (motion.Active(m)) return true;
    if (task_pill_pop_at_ != 0 && now - task_pill_pop_at_ < kTaskPillPopMs + 40)
        return true;
    if (ticks_active_ || motion_frame_wanted_) return true;
    if (m < tab_motion_until_ || m < row_leave_until_ || m < mtime_flash_until_ ||
        m < splitter_motion_until_ || m < spring_ring_until_)
        return true;
    return list_loading_active_ || folder_size_anim_active_ || task_pill_spinning_;
}

std::vector<MainRenderer::PaintedSelection> MainRenderer::FrameSelections(const WindowViewModel& vm) {
    std::vector<PaintedSelection> result;
    const auto append = [&](const PaneViewModel& pane) {
        result.push_back({pane.selection_owner, pane.snapshot.get(), pane.selection_revision,
            pane.selected_index, pane.selected_count, pane.all_selected});
    };
    if (vm.pane_slots.empty()) append(vm.pane);
    else for (const auto& slot : vm.pane_slots) append(slot.pane);
    return result;
}

bool MainRenderer::PartialRedrawSafe(const WindowViewModel& vm) const {
    // Hover damage does not cover rows deselected elsewhere in the pane.
    // Compare values captured for the previous frame, never the live set pointer.
    const PaneViewModel* marquee_pane = ActiveMarqueePane(vm);
    const bool cur_marquee = marquee_pane && marquee_pane->marquee_active;
    return painted_selections_ == FrameSelections(vm) &&
        last_marquee_active_ == cur_marquee &&
        !last_frame_overlay_ && !OverlayUp(vm) && !NonHoverMotionActive();
}

bool MainRenderer::HoverRowDamage(int pane_index, int old_source, int new_source,
                                  D2D1_RECT_F* out) const {
    if (!out || last_marquee_active_ || pane_index < 0 || pane_index >= static_cast<int>(drawn_rows_.size())) return false;
    if (tree_guides_drawn_[static_cast<size_t>(pane_index)]) return false;
    const auto& rows = drawn_rows_[static_cast<size_t>(pane_index)];
    if (rows.empty()) return false;
    D2D1_RECT_F r{};
    bool any = false;
    for (const int source : {old_source, new_source}) {
        if (source < 0) continue;
        const auto it = std::find_if(rows.begin(), rows.end(),
                                     [&](const auto& row) { return row.first == source; });
        if (it == rows.end()) return false;
        UnionInto(r, any, it->second);
    }
    UnionInto(r, any, list_hover_motion_[static_cast<size_t>(pane_index)].Span());
    if (!any) return false;
    const float margin = 4.0f * scale_;
    *out = D2D1::RectF(r.left - margin, r.top - margin, r.right + margin, r.bottom + margin);
    return true;
}

bool MainRenderer::HoverMotionDamage(D2D1_RECT_F* out) const {
    if (!out || last_marquee_active_) return false;
    const uint64_t m = motion::NowMs();
    D2D1_RECT_F r{};
    bool any = false;
    for (size_t i = 0; i < list_hover_motion_.size(); ++i) {
        if (!list_hover_motion_[i].Active(m)) continue;
        if (i >= drawn_rows_.size() || drawn_rows_[i].empty()) return false;
        UnionInto(r, any, list_hover_motion_[i].Span());
    }
    if (!any) return false;
    const float margin = 4.0f * scale_;
    *out = D2D1::RectF(r.left - margin, r.top - margin, r.right + margin, r.bottom + margin);
    return true;
}

bool MainRenderer::MarqueePartialDamage(const WindowViewModel& vm, D2D1_RECT_F* out) const {
    if (!out || !last_marquee_active_) return false;
    const PaneViewModel* pane = ActiveMarqueePane(vm);
    if (!pane || !pane->marquee_active) return false;
    if (!PartialRedrawSafe(vm)) return false;
    if (pane->scroll_x != last_marquee_scroll_x_ ||
        pane->scroll_y != last_marquee_scroll_y_ ||
        pane->view_mode != last_marquee_view_mode_) return false;
    if (glass_luma_grid_.Generation() != last_marquee_luma_gen_) return false;
    if (last_marquee_list_rect_.right <= last_marquee_list_rect_.left ||
        last_marquee_list_rect_.bottom <= last_marquee_list_rect_.top) return false;
    D2D1_RECT_F u{};
    bool any = false;
    UnionInto(u, any, last_marquee_rect_);
    UnionInto(u, any, pane->marquee_rect);
    if (!any) return false;
    const float pad = std::ceil(3.0f * scale_);
    u.left = (std::max)(last_marquee_list_rect_.left, u.left - pad);
    u.top = (std::max)(last_marquee_list_rect_.top, u.top - pad);
    u.right = (std::min)(last_marquee_list_rect_.right, u.right + pad);
    u.bottom = (std::min)(last_marquee_list_rect_.bottom, u.bottom + pad);
    if (u.right <= u.left || u.bottom <= u.top) return false;
    *out = u;
    return true;
}

void MainRenderer::ResetEmbeddedBackdrop() noexcept {
    if (embedded_backdrop_ || embedded_backdrop_gpu_) {
        embedded_backdrop_updated_this_frame_ = true;
    }
    embedded_backdrop_.reset();
    embedded_backdrop_gpu_.Reset();
    embedded_backdrop_gpu_device_ = nullptr;
    embedded_backdrop_key_ = {};
    embedded_backdrop_source_gen_ = 0;
    embedded_backdrop_recheck_ = false;
    embedded_backdrop_needs_full_frame_ = false;
    external_embedded_active_ = false;
    external_embedded_handle_ = nullptr;
    external_embedded_gen_ = 0;
}

void MainRenderer::UpdateEmbeddedBackdropInRender(const WindowViewModel& vm,
                                                  const D2D1_RECT_F& content_rect,
                                                  float content_radius,
                                                  bool has_pixels,
                                                  uint64_t source_gen) {
    embedded_backdrop_needs_full_frame_ = false;
    embedded_backdrop_area_ = {};
    if (!vm.settings_open || !embedded_backdrop_glass_ || !has_pixels) {
        // Not in settings, not on Liquid Glass, or WUC HostBackdrop (transparent backbuffer):
        // drop GPU backdrop cleanly and never request a full-frame ReadPixels retry.
        ResetEmbeddedBackdrop();
        return;
    }
    if (vm.settings_page != kSettingsPageNativeExtensions || !vm.settings_search_query.empty()) {
        // Another settings tab (e.g. 概览 / 关于): keep cached GPU backdrop for instant return
        // unless the D2D device changed.
        if (compositor_ && embedded_backdrop_gpu_device_ &&
            embedded_backdrop_gpu_device_ != compositor_->D2DDevice()) {
            ResetEmbeddedBackdrop();
        }
        return;
    }
    if (!compositor_ || !compositor_->D2DDevice()) {
        ResetEmbeddedBackdrop();
        return;
    }
    ID2D1Device* const d2d_device = compositor_->D2DDevice();
    if (embedded_backdrop_gpu_device_ && embedded_backdrop_gpu_device_ != d2d_device) {
        ResetEmbeddedBackdrop();
    }
    // Lock capture to the scroll-invariant settings content rect (captured before DrawSettings
    // draws header text/tabs) so header_scroll never shifts `area` or triggers recaptures.
    const float pad_x = (content_radius <= 0.0f) ? (4.0f * scale_) : 0.0f;
    RECT area{
        (std::max)(0L, static_cast<LONG>(std::floor(content_rect.left - pad_x))),
        (std::max)(0L, static_cast<LONG>(std::floor(content_rect.top))),
        (std::min)(static_cast<LONG>(compositor_->Width()), static_cast<LONG>(std::ceil(content_rect.right + pad_x))),
        (std::min)(static_cast<LONG>(compositor_->Height()), static_cast<LONG>(std::ceil(content_rect.bottom))),
    };
    embedded_backdrop_area_ = area;
    if (area.right <= area.left || area.bottom <= area.top) return;

    POINT origin{};
    ClientToScreen(compositor_->Hwnd(), &origin);
    const std::wstring& effective_image =
        (vm.background_image.empty() && glass_wallpaper_) ? *glass_wallpaper_ : vm.background_image;
    const auto& last = embedded_backdrop_key_;
    const bool same = embedded_backdrop_ && embedded_backdrop_->CanDrawOn(d2d_device) &&
        last.area.left == area.left && last.area.top == area.top &&
        last.area.right == area.right && last.area.bottom == area.bottom &&
        last.origin.x == origin.x && last.origin.y == origin.y &&
        last.width == compositor_->Width() && last.height == compositor_->Height() &&
        last.dark == embedded_backdrop_dark_ && last.glass == embedded_backdrop_settings_ &&
        last.image == effective_image && last.d2d_device == d2d_device;

    const ULONGLONG now = GetTickCount64();
    if (same) {
        const bool source_changed = embedded_backdrop_live_ && (source_gen != embedded_backdrop_source_gen_);
        const bool live_due = source_changed && (now - embedded_backdrop_at_ >= 66u);
        const bool settle_due = embedded_backdrop_recheck_ && (now - embedded_backdrop_at_ >= 300u);
        if ((!live_due && !settle_due) || frame_partial_) return;
        embedded_backdrop_recheck_ = false;
    } else {
        if (frame_partial_) {
            embedded_backdrop_needs_full_frame_ = true;
            return;
        }
        embedded_backdrop_recheck_ = true;
    }

    RECT clamped = area;
    if (!compositor_->CopyTargetRegionToBitmap(clamped, embedded_backdrop_gpu_, /*flush_dc=*/true)) {
        ResetEmbeddedBackdrop();
        return;
    }
    embedded_backdrop_gpu_device_ = d2d_device;
    embedded_backdrop_key_ = EmbeddedBackdropKey{
        area, origin, compositor_->Width(), compositor_->Height(),
        embedded_backdrop_dark_, embedded_backdrop_settings_, effective_image, d2d_device};
    embedded_backdrop_at_ = now;
    embedded_backdrop_source_gen_ = source_gen;

    auto backdrop = std::make_shared<EmbeddedBackdrop>();
    backdrop->bitmap = embedded_backdrop_gpu_;
    backdrop->d2d_device = d2d_device;
    backdrop->area = clamped;
    backdrop->generation = ++embedded_backdrop_generation_;
    embedded_backdrop_ = std::move(backdrop);
    embedded_backdrop_updated_this_frame_ = true;
}

bool MainRenderer::CaptureEmbeddedBackdrop(bool full_frame) {
    if (embedded_backdrop_needs_full_frame_ && !full_frame) return false;
    embedded_backdrop_needs_full_frame_ = false;
    return true;
}

void MainRenderer::Render(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                          const Theme& base_theme) {
    frame_height_ = rect.bottom;
    frame_rect_ = rect;
    glass_backdrop_active_ = false;
    sharp_underlay_active_ = false;
    flyout_backdrop_pixels_ = false;
    flyout_native_backdrop_ = false;
    embedded_backdrop_updated_this_frame_ = false;
    embedded_backdrop_needs_full_frame_ = false;
#ifdef PULSE_WINDOW_GLASS
    if (live_glass_) live_glass_->BeginOverlays();
#endif
    flyout_settings_ = vm.window_glass;
    flyout_settings_.menus = flyout_settings_.menus && !vm.safe_mode;
    if (vm.window_effect != WindowEffect::LiquidGlass) in_frame_flyout_.reset();
    Theme theme = base_theme;
    const bool system_colors = vm.high_contrast || IsHighContrast();
    // 文件对话框和主窗口共用浏览组件：选择器布局也走 LiquidGlassUI 玻璃（列表卡片、表头、
    // 工具栏控件），其它嵌入宿主保持原样。
    const bool picker_glass = EmbeddedPickerLayout();
    glass_style_.Begin(compositor_ ? compositor_->Dc() : nullptr, vm, theme, scale_, embedded_ && !picker_glass, system_colors);
    // Change geometry before building this frame's hit maps. Keep the compact
    // workspace on short displays, and leave embedded and system layouts intact.
    const bool floating = !embedded_ && glass_style_.Workspace() && rect.right >= 760 * scale_ && rect.bottom >= 620 * scale_;
    if (floating_chrome_ != floating) {
        floating_chrome_ = floating;
        SetScale(scale_);
        UpdateTabLayout(vm, rect.right);
    }
    // An embedded browser owns its outer surface but still hosts shared widgets.
    painter_.BindGlass(embedded_ && !picker_glass && !system_colors && !vm.safe_mode ? nullptr : &glass_style_);
    if (!IsHighContrast()) SetFolderAccent(base_theme.accent);
    const bool glass_text = (!embedded_ || external_glass_backdrop_) && vm.window_effect == WindowEffect::LiquidGlass && !IsHighContrast();
    if (vm.button_pressed) theme.fill_hover = theme.fill_pressed;
    if (corner_extra_dip_ > 0.0f) {
        theme.radius_control += corner_extra_dip_;
        theme.radius_flyout += corner_extra_dip_;
        theme.radius_window += corner_extra_dip_;
    }
    if (!compositor_ || !compositor_->Dc()) return;
    ScopedGlassBrushCache glass_brush_scope{&glass_brushes_};
    if (last_settings_open_ != vm.settings_open) {
        last_settings_open_ = vm.settings_open;
        if (!vm.settings_open) glass_preview_thumbs_.reset();
        if (!external_glass_backdrop_) glass_luma_grid_.Reset();
    } else if (!vm.settings_open && glass_preview_thumbs_) {
        glass_preview_thumbs_.reset();
    }
    struct GlassFrameGuard {
        fluent::Painter& painter;
        bool& active;
        ~GlassFrameGuard() {
            painter.SetGlassMode(false, 0.0f);
            active = false;
        }
    } glass_frame_guard{painter_, glass_backdrop_active_};
    const auto perf_start = std::chrono::steady_clock::now();
    frame_perf_ = {};
    PULSE_SCENE_MARK("scene_enter");
    ++motion_frame_;
    asst_drawn_ = false;   // DrawSettingsAssistant sets it again
    last_frame_overlay_ = OverlayUp(vm);
    painted_selections_ = FrameSelections(vm);
    last_marquee_list_rect_ = {};
    {
        const PaneViewModel* mp = ActiveMarqueePane(vm);
        last_marquee_active_ = mp && mp->marquee_active;
        if (last_marquee_active_) {
            last_marquee_rect_ = mp->marquee_rect;
            last_marquee_scroll_x_ = mp->scroll_x;
            last_marquee_scroll_y_ = mp->scroll_y;
            last_marquee_view_mode_ = mp->view_mode;
        } else {
            last_marquee_rect_ = {};
        }
    }
    thumbnail_cache_.AdvanceFrame(notify_hwnd_, !frame_partial_);
    folder_thumbnail_cache_.BeginFrame(notify_hwnd_, !frame_partial_);
    struct FolderFrameScope {
        FolderThumbnailCache& cache;
        ThumbnailCache& thumbnails;
        bool& motion_wanted;
        ~FolderFrameScope() {
            cache.EndFrame();
            thumbnails.EndInterestFrame();
            if (thumbnails.TakeUploadFrameRequest()) motion_wanted = true;
            if (cache.TakeUploadFrameRequest()) motion_wanted = true;
        }
    } folder_frame{folder_thumbnail_cache_, thumbnail_cache_, motion_frame_wanted_};
    // One timestamp per frame: every glide and the sidebar width agree.
    motion_now_ = motion::NowMs();
    uintptr_t active_tab = 0;
    for (const auto& tab : vm.tabs) if (tab.active) { active_tab = tab.id; break; }
    if (active_tab != content_tab_identity_) {
        // Switching tabs is not folder navigation. Retire the previous tab's
        // row motion before drawing; never morph two unrelated listings.
        nav_enter_ = {}; list_shift_ = {}; view_morph_ = {};
        list_hover_motion_ = {}; item_check_motion_ = {}; link_pill_motion_ = {};
        list_loading_since_ = {}; folder_size_pending_since_ = {};
        split_pane_motion_ = {};
        content_tab_identity_ = active_tab;
    }
    BeginPaneZoomMotion(vm);
    caret_due_ms_ = 0;
    list_loading_active_ = false;
    folder_size_anim_active_ = false;
    motion_frame_wanted_ = false;
    landing_rects_.clear();
    if (collapse_anim_) {
        // Sampled once per frame so every layout query agrees on the width.
        // Motion v2 "rail": the width rides the smooth spring (seb-sidebar-collapse).
        const float ms = static_cast<float>(motion_now_ - collapse_start_);
        const float target = sidebar_collapsed_ ? 1.0f : 0.0f;
        if (ms >= static_cast<float>(motion::SpringSettleMs(motion::spring::Smooth))) {
            collapse_value_ = target;
            collapse_anim_ = false;
        } else {
            const float p = SidebarCollapseProgress(ms);
            collapse_value_ = std::clamp(collapse_from_ + (target - collapse_from_) * p, 0.0f, 1.0f);
        }
    }
    // Pulse 助手: the docked column width is frame-stable like the sidebar's.
    ai_panel_.Tick(motion_now_);
    if (details_anim_) {
        const float ms = static_cast<float>(motion_now_ - details_anim_start_);
        const float target = details_visible_ ? 1.0f : 0.0f;
        if (ms >= static_cast<float>(motion::SpringSettleMs(motion::spring::Smooth))) {
            details_value_ = target;
            details_anim_ = false;
        } else {
            const float p = motion::SpringProgress(motion::spring::Smooth, ms);
            details_value_ = std::clamp(details_from_ + (target - details_from_) * p, 0.0f, 1.0f);
        }
    }
    ID2D1DeviceContext* dc = compositor_->Dc();
    icon_cache_.SetDeviceContext(compositor_->Dc());
    icon_theme_cache_.SetDeviceContext(compositor_->Dc());
    open_with_icons_.SetDeviceContext(compositor_->Dc());
    UpdateBrushes(theme);
    glass_base_theme_ = theme;
    text_background_ = theme.bg;
    painter_.BeginFrame(theme, IsHighContrast());
    painter_.SetGlassMode(false, 0.0f);
    PULSE_SCENE_MARK("scene_resources");

    material_.InvalidateForGeneration(vm.theme_material_generation);
    // None effect + selected image: the (optionally blurred) wallpaper covers
    // the window base; the title scrim, one shared sheet and the pane cards
    // stack over it with the opacities from ComputeLayerAlphas.
    const bool image_mode = vm.window_effect == WindowEffect::None &&
                            !vm.background_image.empty() && !IsHighContrast();
    if (vm.window_effect != WindowEffect::LiquidGlass) {
        window_glass_.reset();
        InvalidateGlassZoneCaches();
    }
    bool backdrop_drawn = false;
    D2D1_RECT_F settings_content_rect{};
    float settings_content_radius = 0.0f;
#ifdef PULSE_WINDOW_GLASS
    bool realtime = false, battery_static = false;
    bool sharp_native_optics = false;
    bool sharp_full_coverage = false;
    bool plate_fallback = false;
    std::array<GlassPanelSpec, 8> glass_panels_buf{};
    size_t glass_panel_count = 0;
    if (glass_text) {
        battery_static = MainLiveGlass::IsBatteryStatic(vm.window_glass.battery);
        realtime = vm.window_glass.rate != 0 && !battery_static;
        WindowGlassSettings luma_settings = vm.window_glass;
        luma_settings.Normalize();
        if (battery_static) {
            luma_settings.custom = true;
            luma_settings.dispersion = 0;
            luma_settings.frost = (std::max)(luma_settings.frost, 58);
        }
        glass_luma_grid_.BeginFrame(motion_now_, luma_settings, window_dragging_);
        glass_panel_count = CollectGlassPanels(vm, rect, glass_panels_buf,
                                               &settings_content_rect, &settings_content_radius);
    }
    // A static popup samples FrameCopy(), which cannot see the composition
    // layer below the foreground. Paint a complete plate for the snapshot,
    // but leave that lower layer bound so no display frame loses its glass.
    const bool can_use_external_glass = external_glass_backdrop_ && glass_text && !image_mode;
    const bool needs_static_popup_plate = can_use_external_glass && !embedded_ && !realtime &&
        compositor_->TrackingFlyoutFrames();
    const std::span<const GlassPanelSpec> glass_panels(glass_panels_buf.data(), glass_panel_count);
    const bool win11 = os::TrueWindowsBuild() >= 22000u;
    const float shell_radius_dip = WindowCornerRadiusDip(compositor_->Hwnd());   // 自绘大圆角时为 24
    const float shell_radius_px = shell_radius_dip * scale_;
    const auto draw_static_plate = [&](bool force_battery_frost, bool log_trace,
                                       bool invalidate_on_failure = true) -> bool {
        if (vm.background_image.empty()) {
            static thread_local uint64_t s_wall_checked_ms = 0;
            static thread_local std::wstring s_resolved_wall;
            if (!glass_wallpaper_ || motion_now_ < s_wall_checked_ms ||
                motion_now_ - s_wall_checked_ms >= 3000u) {
                s_resolved_wall = ResolveDesktopWallpaperPath();
                s_wall_checked_ms = motion_now_;
            }
            if (!glass_wallpaper_ || *glass_wallpaper_ != s_resolved_wall) {
                glass_wallpaper_ = s_resolved_wall;
            }
        }
        const auto& path = vm.background_image.empty() ? *glass_wallpaper_ : vm.background_image;
        auto* source = path.empty() ? nullptr : material_.SourceBitmap(path);
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
        bool ok = false;
        if (source && SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(bitmap.GetAddressOf())))) {
            if (!window_glass_) window_glass_ = std::make_shared<WindowGlassPlate>();
            auto settings = vm.window_glass;
            if (force_battery_frost) {
                settings.custom = true;
                settings.dispersion = 0;
                settings.frost = (std::max)(settings.frost, 58);
            }
            ok = window_glass_->DrawLayers(
                compositor_->Hwnd(), dc, bitmap.Get(), rect, glass_panels, scale_, vm.dark, settings,
                &glass_luma_grid_, shell_radius_dip);
        }
        if (!ok && invalidate_on_failure) glass_luma_grid_.Invalidate();
#ifdef PULSE_WITH_SELFTEST
        if (log_trace && GetEnvironmentVariableW(L"PULSE_TEST_GLASS_TRACE", nullptr, 0))
            fwprintf(stderr, L"glass settings=%d rect=%.0f,%.0f,%.0f,%.0f source=%d drawn=%d path=%ls\n",
                vm.settings_open, rect.left, rect.top, rect.right, rect.bottom,
                source != nullptr, ok, path.c_str());
#else
        (void)log_trace;
#endif
        return ok;
    };
    // On a cold decode, keep drawing over the existing glass. The wallpaper
    // worker invalidates this window when its image is ready for a later frame.
    const bool static_popup_plate_drawn = needs_static_popup_plate &&
        draw_static_plate(battery_static, false, /*invalidate_on_failure=*/false);
    const bool use_external_glass = can_use_external_glass && !static_popup_plate_drawn;
    if (!realtime || use_external_glass) {
        PauseWindowUnderlay(compositor_->Hwnd());
        if (live_glass_) {
            live_glass_->Detach(*compositor_);
            live_glass_.reset();
        }
    }
#endif
    const bool native_canvas = glass_style_.DrawBackdrop(rect);
    if (native_canvas) {
        material_.ReleaseIfLoaded();
        backdrop_drawn = true;
    } else if (embedded_ && !use_external_glass) {
        // The host window owns the backdrop; only the shared sheet is tinted.
    } else if (image_mode) {
        backdrop_drawn = material_.DrawSourceCover(dc, rect, vm.background_image,
                                                   WallpaperBlurDip(vm.wallpaper_blur) * scale_);
#ifdef PULSE_WINDOW_GLASS
    } else if (use_external_glass) {
        // Dedicated WindowGlassThread (or PickerWindowGlass) owns the WUC backdrop below us.
        // UI swapchain stays transparent (0 ms glass HLSL/WGC/video cost on the UI thread);
        // keep shell & panel veils synced on glass_luma_grid_ (< 5 us CPU) for exact zone ink.
        WindowGlassSettings eff = vm.window_glass;
        eff.Normalize();
        if (battery_static) {
            eff.custom = true;
            eff.dispersion = 0;
            eff.frost = (std::max)(eff.frost, 58);
        }
        detail::SyncLumaPanels(&glass_luma_grid_, eff, glass_panels);
        (void)detail::ComputeGlassLayerPlan(
            rect, scale_, shell_radius_dip, vm.dark, glass_panels, eff, &glass_luma_grid_);
        if (embedded_) {
            DrawGlassFallbackPanels(dc, rect, glass_panels, scale_, vm.dark,
                                    eff.opacity, glass_luma_grid_, &eff, &glass_brushes_);
        }
        window_glass_.reset();
        if (vm.background_image.empty() && !needs_static_popup_plate) material_.ReleaseIfLoaded();
        backdrop_drawn = true;
        sharp_underlay_active_ = realtime;
#ifdef PULSE_WITH_SELFTEST
        if (GetEnvironmentVariableW(L"PULSE_TEST_GLASS_TRACE", nullptr, 0))
            fwprintf(stderr, L"glass-input=ExternalThread settings=%d drawn=1 refracting=1 wallpaper_reads=0\n",
                     vm.settings_open);
#endif
    } else if (realtime) {
        const HWND hwnd = compositor_->Hwnd();
        const bool visible = IsWindowVisible(hwnd) && !IsIconic(hwnd);
        if (visible && !underlay_source_) {
            underlay_source_ = std::make_shared<WindowUnderlaySource>();
            SetTimer(hwnd, kWindowUnderlayPoll, 250, nullptr);
        }
        RECT source_screen{};
        POINT origin{};
        ID2D1Bitmap1* sharp = visible && underlay_source_ ? underlay_source_->Update(hwnd,
            compositor_->GlassSourceDevice(), dc, kWindowUnderlayFrame,
            GlassDisplayRate(hwnd, vm.window_glass.rate), true, source_screen) : nullptr;
        const uint64_t source_gen = underlay_source_ ? underlay_source_->FrameGeneration() : 0u;
        bool native_optics = false;
        bool wuc_drawn = false;
        if (sharp && ClientToScreen(hwnd, &origin)) {
            const auto clip = WindowRefractedUnderlay::Coverage(source_screen, origin, rect);
            const bool full = clip.left == rect.left && clip.top == rect.top &&
                              clip.right == rect.right && clip.bottom == rect.bottom;
            sharp_full_coverage = full;
            if (full) {
                if (live_glass_) {
                    live_glass_->Detach(*compositor_);
                    live_glass_.reset();
                }
            } else {
                // Noncaptured pixels remain the live compositor backdrop on Win11, or
                // the static glass plate on Win10, never a stretched edge texel.
                if (win11) {
                    if (!live_glass_) live_glass_ = std::make_shared<MainLiveGlass>();
                    wuc_drawn = live_glass_->Update(*compositor_, vm.window_glass, scale_, vm.dark, nullptr, shell_radius_px);
                    backdrop_drawn = wuc_drawn;
                } else {
                    plate_fallback = draw_static_plate(false, false);
                    backdrop_drawn = plate_fallback;
                }
                if (!backdrop_drawn) {
                    MakeBrush(dc, theme.bg, brBg_);
                    dc->FillRectangle(rect, brBg_.get());
                }
            }
            if (!underlay_pass_) underlay_pass_ = std::make_shared<WindowRefractedUnderlay>();
            native_optics = underlay_pass_->DrawLayers(
                dc, sharp, source_screen, origin, rect, glass_panels, scale_, vm.dark, vm.window_glass,
                &glass_luma_grid_, compositor_->GlassSourceDevice(), hwnd, kWindowUnderlayFrame,
                source_gen, shell_radius_dip, /*opaque_copy=*/full && !frame_partial_);
        }
        if (!native_optics) {
            // Keep underlay_pass_ resident across transient desktop-fallback edges
            // (released on minimize, device reset, or leaving realtime LiquidGlass).
            if (win11) {
                if (!live_glass_) live_glass_ = std::make_shared<MainLiveGlass>();
                wuc_drawn = wuc_drawn || live_glass_->Update(*compositor_, vm.window_glass, scale_, vm.dark, nullptr, shell_radius_px);
            }
            if (wuc_drawn) {
                backdrop_drawn = true;
                window_glass_.reset();
                if (vm.background_image.empty()) material_.ReleaseIfLoaded();
                glass_luma_grid_.Invalidate();
                DrawGlassFallbackPanels(dc, rect, glass_panels, scale_, vm.dark,
                                        vm.window_glass.opacity, glass_luma_grid_, &vm.window_glass, &glass_brushes_);
            } else {
                // Win10 (<22000) has no HostBackdropBrush; fall back to WindowGlassPlate
                // before ever dropping to solid theme.bg.
                if (!plate_fallback) plate_fallback = draw_static_plate(false, false);
                backdrop_drawn = plate_fallback;
            }
        } else {
            window_glass_.reset();
            if (vm.background_image.empty()) material_.ReleaseIfLoaded();
            backdrop_drawn = true;
            sharp_native_optics = true;
            sharp_underlay_active_ = true;
        }
#ifdef PULSE_WITH_SELFTEST
        if (GetEnvironmentVariableW(L"PULSE_TEST_GLASS_TRACE", nullptr, 0))
            fwprintf(stderr, L"glass-input=%ls settings=%d drawn=%d refracting=%d wallpaper_reads=%d\n",
                     native_optics ? L"SharpWindow" : (plate_fallback ? L"StaticPlate" : L"HostBackdrop"),
                     vm.settings_open, backdrop_drawn,
                     native_optics || plate_fallback || (live_glass_ && live_glass_->Refracting()),
                     plate_fallback ? 1 : 0);
#else
        (void)native_optics;
#endif
        if (!backdrop_drawn) {
            // Plain readable canvas, never a wallpaper masquerading as a live desktop sample.
            MakeBrush(dc, theme.bg, brBg_);
            dc->FillRectangle(rect, brBg_.get());
        }
    } else if (vm.window_effect == WindowEffect::LiquidGlass && !IsHighContrast()) {
        backdrop_drawn = static_popup_plate_drawn || draw_static_plate(battery_static, true);
#endif
    } else {
        backdrop_drawn = material_.DrawBackdrop(
            dc, rect, vm.window_effect, vm.dark,
            (vm.window_effect == WindowEffect::None) ? std::wstring{} : vm.background_image);
    }
    PULSE_SCENE_MARK("scene_backdrop");
    LayerAlphas layers = ComputeLayerAlphas(image_mode, backdrop_drawn,
        vm.backdrop_enabled, vm.dark, vm.wallpaper_look, vm.wallpaper_blur, vm.frame_transparency);
#ifdef PULSE_WINDOW_GLASS
    if (glass_text && backdrop_drawn) {
        layers = ClearGlassFrameLayers(layers);
        glass_backdrop_active_ = true;
        if (use_external_glass) {
            // Backdrop lives on a dedicated DirectComposition swapchain below us, not in our pixels.
            flyout_backdrop_pixels_ = false;
            flyout_native_backdrop_ = false;
        } else {
            // A WUC HostBackdrop is composed behind this bitmap, not captured in it.
            flyout_backdrop_pixels_ = !embedded_ && (!realtime || (sharp_native_optics && sharp_full_coverage) || plate_fallback);
            // Unlike the painter's temporary glass flag, late hover / notification overlays
            // use this binding after Render() and before the swapchain is presented.
            flyout_native_backdrop_ = !flyout_backdrop_pixels_ && !embedded_ && live_glass_ && live_glass_->Attached();
        }
    }
#endif
    // Embedded pickers own their HWND lens / static plate. Keep the main layout
    // embedded without painting a second title/sheet/pane over the verified material.
    if (native_canvas || (embedded_ && vm.window_effect == WindowEffect::LiquidGlass && vm.backdrop_enabled))
        layers = ClearGlassFrameLayers(layers);
    // 面板做成卡片: over a wallpaper the panels float apart with the wallpaper
    // between them (no shared sheet; the cards carry its cover).
    const bool panel_cards = PanelCardsShown() && image_mode && backdrop_drawn && !glass_backdrop_active_ &&
                             !vm.settings_open && !IsHighContrast();
    if (panel_cards) layers = PanelCardLayers(layers, vm.dark);
    panel_cards_through_ = panel_cards && SidebarFullHeight() && BrandAligned() &&
                           !(user_sidebar_collapsed_ || SidebarAutoCollapsed(rect.right));
    if (!backdrop_drawn && !vm.backdrop_enabled) {
        // Lower pane opacity must reveal the theme canvas when no material or
        // wallpaper exists, instead of exposing an unpainted transparent base.
        MakeBrush(dc, theme.bg, brBg_);
        dc->FillRectangle(rect, brBg_.get());
    }
    sheet_alpha_ = layers.sheet;
    card_alpha_ = layers.card;
    pane_alpha_ = layers.pane;
    if (pane_alpha_ >= 0.0f) {
        // The colour the stacked layers would have given the card.
        const float w = layers.pane_mix[0] + layers.pane_mix[1] + layers.pane_mix[2];
        const auto mix = [&](float D2D1_COLOR_F::*c) {
            return w > 0.0f ? (layers.pane_mix[0] * (theme.surface_title.*c) + layers.pane_mix[1] * (theme.surface_sheet.*c) +
                               layers.pane_mix[2] * (theme.surface_card.*c)) / w
                            : theme.surface_card.*c;
        };
        pane_color_ = D2D1::ColorF(mix(&D2D1_COLOR_F::r), mix(&D2D1_COLOR_F::g), mix(&D2D1_COLOR_F::b), pane_alpha_);
    }
    auto tint_background = [&](D2D1_RECT_F bounds, D2D1_COLOR_F color, float alpha) {
        if (bounds.right <= bounds.left || bounds.bottom <= bounds.top || alpha <= 0) return;
        MakeBrush(dc, WithAlpha(color, alpha), brBg_);
        dc->FillRectangle(bounds, brBg_.get());
    };
    // 框架透明度 over a wallpaper (material.frameTransparency above 10): the
    // title and toolbar rows thin out and fade into the body's scrim below
    // them, so the wallpaper shows at the top of the window (效果图 v3 极光).
    const float frame_fade = image_mode && backdrop_drawn && !vm.settings_open && !IsHighContrast()
        ? FrameFadeOverWallpaper(vm.wallpaper_frame) : 0.0f;
    const float fade_band = std::round(title_bar_height_ + toolbar_height_);
    const float fade_ramp = std::round(48.0f * scale_);
    auto tint_faded = [&](D2D1_RECT_F bounds, D2D1_COLOR_F color, float alpha) {
        if (frame_fade <= 0.0f || alpha <= 0.0f) {
            tint_background(bounds, color, alpha);
            return;
        }
        const float top_alpha = alpha * (1.0f - frame_fade);
        const float band_bottom = std::clamp(fade_band, bounds.top, bounds.bottom);
        const float ramp_bottom = std::clamp(fade_band + fade_ramp, bounds.top, bounds.bottom);
        tint_background({bounds.left, bounds.top, bounds.right, band_bottom}, color, top_alpha);
        if (ramp_bottom > band_bottom) {
            const D2D1_GRADIENT_STOP stops[2] = {{0.0f, WithAlpha(color, top_alpha)}, {1.0f, WithAlpha(color, alpha)}};
            ComPtr<ID2D1GradientStopCollection> collection;
            ComPtr<ID2D1LinearGradientBrush> ramp;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &collection)) && collection.get() &&
                SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, fade_band),
                                                        D2D1::Point2F(0.0f, fade_band + fade_ramp)),
                    collection.get(), &ramp)) && ramp.get())
                dc->FillRectangle(D2D1::RectF(bounds.left, band_bottom, bounds.right, ramp_bottom), ramp.get());
            else
                tint_background({bounds.left, band_bottom, bounds.right, ramp_bottom}, color, alpha);
        }
        tint_background({bounds.left, ramp_bottom, bounds.right, bounds.bottom}, color, alpha);
    };
    if (layers.title > 0.0f) {
        tint_faded(rect, theme.surface_title, layers.title);
    }
    // One sheet below the title strip carries the toolbar, sidebar and status
    // bar; the active tab uses the same fill and meets it on a whole pixel so
    // translucent layers never double up into a seam.
    if (sheet_alpha_ > 0.0f) {
        const float sheetTop = std::round(title_bar_height_);
        tint_faded({rect.left, sheetTop, rect.right, rect.bottom}, theme.surface_sheet, sheet_alpha_);
        // 侧边栏通顶: the sidebar's column is sheet up to the window top, the
        // brand standing on it, so the column reads as one piece.
        if (SidebarFullHeight() && BrandAligned())
            tint_background({rect.left, rect.top, rect.left + std::round(TitleSidebarWidth(rect.right)), sheetTop},
                            theme.surface_sheet, sheet_alpha_);
    }
    if (panel_cards) {
        sheet_alpha_ = card_alpha_;  // what used the sheet (the active tab) is a card too
        DrawPanelCards(vm, rect, theme);
    }
    if (!embedded_) {
        // Premultiplied stack of what was just painted under the content: the canvas (when no backdrop),
        // the title layer and the sheet. A backdrop this renderer drew itself cannot show through a
        // child window (DWM shows it opaque), so that case falls back to the opaque canvas under the
        // same layers; on liquid glass the child then draws this window's glass itself from a capture
        // (CaptureEmbeddedBackdrop), the wash only until the first one.
        float r = 0, g = 0, b = 0, a = 0;
        const auto over = [&](D2D1_COLOR_F c, float alpha) {
            r = c.r * alpha + r * (1 - alpha); g = c.g * alpha + g * (1 - alpha);
            b = c.b * alpha + b * (1 - alpha); a = alpha + a * (1 - alpha);
        };
        if (backdrop_drawn || !vm.backdrop_enabled) over(theme.bg, 1.0f);
        if (layers.title > 0.0f) over(theme.surface_title, layers.title);
        if (sheet_alpha_ > 0.0f) over(theme.surface_sheet, sheet_alpha_);
        embedded_wash_ = a > 0.0f ? D2D1::ColorF(r / a, g / a, b / a, a) : D2D1::ColorF(0, 0.0f);
        embedded_backdrop_dark_ = vm.dark;
        embedded_backdrop_glass_ = glass_backdrop_active_;
        embedded_backdrop_settings_ = vm.window_glass;
        if (embedded_backdrop_image_ != vm.background_image) embedded_backdrop_image_ = vm.background_image;
        uint64_t embedded_source_gen = 0;
#ifdef PULSE_WINDOW_GLASS
        embedded_backdrop_live_ = realtime;
        if (use_external_glass) {
            // External WindowGlassThread delivers the embedded GPU backdrop via shared texture.
            if (!vm.settings_open || !glass_backdrop_active_) {
                ResetEmbeddedBackdrop();
            } else if (compositor_ && embedded_backdrop_gpu_device_ &&
                       embedded_backdrop_gpu_device_ != compositor_->D2DDevice()) {
                ResetEmbeddedBackdrop();
            }
        } else {
            if (sharp_native_optics && underlay_source_) embedded_source_gen = underlay_source_->FrameGeneration();
            UpdateEmbeddedBackdropInRender(vm, settings_content_rect, settings_content_radius,
                                           flyout_backdrop_pixels_, embedded_source_gen);
        }
#else
        UpdateEmbeddedBackdropInRender(vm, settings_content_rect, settings_content_radius,
                                       flyout_backdrop_pixels_, embedded_source_gen);
#endif
    }

    glass_zone_cache_ctx_ = {};
    if (glass_backdrop_active_) {
        const WindowGlassSettings& gs = glass_luma_grid_.GlassSettings();
        uint64_t sig = 0xcbf29ce484222325ULL;
        sig = GlassCacheHashMix(sig, vm.dark ? 1ULL : 0ULL);
        sig = GlassCacheHashMix(sig, window_dragging_ ? 1ULL : 0ULL);
        sig = GlassCacheHashMix(sig, (uint64_t(uint32_t(gs.preset)) << 32) | uint32_t(gs.opacity));
        sig = GlassCacheHashMix(sig, (uint64_t(uint32_t(gs.frost)) << 32) | uint32_t(gs.thickness));
        sig = GlassCacheHashMix(sig, gs.custom ? 1ULL : 0ULL);
        sig = GlassCacheHashColor(sig, glass_base_theme_.bg);
        sig = GlassCacheHashColor(sig, glass_base_theme_.accent);
        sig = GlassCacheHashColor(sig, glass_base_theme_.fill_hover);
        sig = GlassCacheHashFloat(sig, corner_extra_dip_);
        sig = GlassCacheHashFloat(sig, scale_);
        sig = GlassCacheHashRect(sig, frame_rect_);
#ifdef PULSE_WINDOW_GLASS
        sig = GlassCacheHashMix(sig, glass_panel_count);
        for (size_t i = 0; i < glass_panel_count; ++i) {
            sig = GlassCacheHashRect(sig, glass_panels_buf[i].rect_dip);
            sig = GlassCacheHashMix(sig, static_cast<uint64_t>(glass_panels_buf[i].zone_id));
        }
#endif
        glass_zone_cache_ctx_.luma_gen = glass_luma_grid_.Generation();
        glass_zone_cache_ctx_.tint_key = GlassTintKey();
        glass_zone_cache_ctx_.sig = sig;
        glass_zone_cache_ctx_.settled = glass_luma_grid_.Valid() && !glass_luma_grid_.HasUnconvergedPolarity();
    }
    last_marquee_luma_gen_ = glass_luma_grid_.Generation();

    auto draw_chrome = [&](unsigned trace_region, GlassZoneId zone, D2D1_RECT_F r,
                           GlassZoneRole role, auto&& draw,
                           float min_veil = -1.0f, float max_veil = -1.0f) {
        if (!glass_backdrop_active_ || r.right <= r.left || r.bottom <= r.top) {
            draw(theme);
            return;
        }
        const auto m = glass_luma_grid_.SampleZonePx(r, rect, vm.dark, zone, min_veil, max_veil);
#ifdef PULSE_WITH_SELFTEST
        if (GetEnvironmentVariableW(L"PULSE_TEST_GLASS_TRACE", nullptr, 0)) {
            fwprintf(stderr, L"glass-ink region=%u light=%d mixed=%d luma=%.2f veil=%.2f valid=%d\n",
                     trace_region, m.light_ink ? 1 : 0, m.mixed ? 1 : 0,
                     m.mean_luma, m.recommended_veil_alpha, m.valid ? 1 : 0);
        }
#else
        (void)trace_region;
#endif
        const Theme zone_theme = MakeGlassZoneTheme(theme, m, true, role);
        ApplyZoneSurface(zone_theme, true, m.recommended_veil_alpha);
        draw(zone_theme);
        ApplyZoneSurface(theme, false, 0.0f);
    };
    const auto touches_damage = [&](const D2D1_RECT_F& r) noexcept {
        return !frame_partial_ || RectIntersects(r, frame_damage_);
    };
    if (!embedded_) {
        const D2D1_RECT_F title_rc{rect.left, rect.top, rect.right, title_bar_height_};
        if (touches_damage(title_rc)) {
            draw_chrome(0, GlassZoneId::TitleTabBar, title_rc,
                        GlassZoneRole::Chrome,
                        [&](const Theme& t) { DrawTitleBar(vm, rect, t); });
        }
    }
    PULSE_SCENE_MARK("scene_title");
    // Over a wallpaper or Mica the docked AI panel is a card like the pane.
    ai_panel_.SetGlass(!embedded_ && card_alpha_ < 0.999f && !IsHighContrast(), card_alpha_,
                       CardFrameColor(theme, vm.dark, card_alpha_));
    // The not-connected empty state shows the services' logos (only called within Draw).
    ai_panel_.SetMarkPainter([this, &theme](std::string_view id, const D2D1_RECT_F& r) {
        DrawProviderMark(id, {}, r, theme);
    });
    if (vm.settings_open) {
        details_preview_bounds_ = {};
        DrawSettings(vm, rect, theme);
        if (ai_panel_.Visible()) {
            // Docked: the column at the sidebar's edge, Settings moved beside it
            // (vm.settings_inset_left / _right); floating: over Settings as elsewhere.
            const float dock = AiDockWidth(rect.right);
            // Settings has no sidebar of its own, so the side comes with the inset.
            const float dock_left = vm.settings_inset_right > 0.0f ? rect.right - dock : rect.left;
            ai_panel_.Draw(compositor_, vm.ai_panel, theme,
                           D2D1::RectF(dock_left, title_bar_height_, dock_left + dock, rect.bottom - status_height_),
                           AiPanelView::DockTargetWidth(rect.right, kSidebarRailWidthDip * scale_, scale_),
                           AiFloatingArea(rect.right, rect.bottom), scale_, motion_now_);
        }
        draw_chrome(3, GlassZoneId::StatusBar, {rect.left, rect.bottom - status_height_, rect.right, rect.bottom},
                    GlassZoneRole::Chrome,
                    [&](const Theme& t) { DrawStatusBar(vm, rect, t); });
    } else {
        const D2D1_RECT_F tb_rc = ToolbarRect(rect.right);
        const D2D1_RECT_F cmd_rc = CommandToolbarRect(rect.right);
        if (touches_damage(tb_rc) || touches_damage(cmd_rc)) {
            draw_chrome(1, GlassZoneId::Toolbar, tb_rc,
                        GlassZoneRole::Chrome,
                        [&](const Theme& t) { DrawToolbar(vm, rect, t); });
        }
        PULSE_SCENE_MARK("scene_toolbar");
        if (favorites_bar_) {
            const float fb_bottom = title_bar_height_ + toolbar_height_;
            const float fb_top = fb_bottom - kFavoritesBarHeightDip * scale_;
            const D2D1_RECT_F fb_rc = D2D1::RectF(ToolbarLeft(rect.right), fb_top, ToolbarRight(rect.right), fb_bottom);
            if (touches_damage(fb_rc)) {
                draw_chrome(4, GlassZoneId::FavoritesBar, fb_rc,
                            GlassZoneRole::Chrome,
                            [&](const Theme& t) { DrawFavoritesBar(vm, rect, t); });
            }
        }
        const bool peek = SidebarPeekVisible(rect.right);
        if (!peek && !SidebarUndocked()) {
            const D2D1_RECT_F sb_rc = SidebarRect(rect.right, rect.bottom);
            if (touches_damage(sb_rc)) {
                draw_chrome(2, GlassZoneId::SidebarCard, sb_rc,
                            GlassZoneRole::Chrome,
                            [&](const Theme& t) { DrawSidebar(vm, rect, t); });
            }
        }
        PULSE_SCENE_MARK("scene_sidebar");
        const auto pane_start = std::chrono::steady_clock::now();
        const bool layoutPreview=PaneLayoutControlsVisible(vm, embedded_ || !StatusBarShown()) && vm.layout_controls.preview_preset>=0;
        if(layoutPreview) dc->PushLayer(D2D1::LayerParameters(ContentRect(rect.right,rect.bottom),nullptr,
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,D2D1::Matrix3x2F::Identity(),.28f),nullptr);
        DrawPane(vm, rect, theme);
        if(layoutPreview) dc->PopLayer();
        DrawPaneZoomMotion(vm, rect);
        frame_perf_.pane_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - pane_start).count());
        PULSE_SCENE_MARK("scene_panes");
        if (vm.details_visible) {
            const D2D1_RECT_F det_rc = DetailsPanelRect(rect.right, rect.bottom);
            if (touches_damage(det_rc)) {
                draw_chrome(5, GlassZoneId::DetailsPanel, det_rc,
                            GlassZoneRole::DetailsPanel,
                            [&](const Theme& t) { DrawDetailsPanel(vm, rect, t); });
            }
        } else details_preview_bounds_ = {};
        if (vm.extension_dock.Visible() && vm.extension_dock.ShowTabStrip()) {
            DrawExtensionDockTabStrip(vm, rect, theme);
        }
        if (ai_panel_.Visible()) {
            const D2D1_RECT_F ai_rc = AiColumnRect(rect.right, rect.bottom);
            if (touches_damage(ai_rc)) {
                ai_panel_.Draw(compositor_, vm.ai_panel, theme, ai_rc,
                               AiPanelView::DockTargetWidth(rect.right, kSidebarRailWidthDip * scale_, scale_),
                               AiFloatingArea(rect.right, rect.bottom), scale_, motion_now_);
            }
        }
        if (SelectionChipFloats() && !vm.toolbar_drop_mode) {
            const auto chip = FloatingSelectionChip(rect.right, rect.bottom, vm.pane.selected_count,
                                                    static_cast<int>(vm.selection_actions.size()));
            if (touches_damage(chip.chip)) {
                draw_chrome(7, GlassZoneId::FloatingPill, chip.chip,
                            GlassZoneRole::SidebarCard,
                            [&](const Theme& t) { DrawSelectionChip(vm, chip, t, true); });
            }
        }
        if (peek) DrawSidebarPeek(vm, rect, theme);
        else if (SidebarUndocked() && ui_chrome_.sidebar_mode == 1) DrawSidebarEdgeHint(rect, theme);
        if (!embedded_ && StatusBarShown()) {
            const D2D1_RECT_F status_rc{rect.left, rect.bottom - status_height_, rect.right, rect.bottom};
            if (touches_damage(status_rc)) {
                draw_chrome(3, GlassZoneId::StatusBar, status_rc,
                            GlassZoneRole::Chrome,
                            [&](const Theme& t) { DrawStatusBar(vm, rect, t); });
            }
        } else if (!embedded_) {
            const D2D1_RECT_F content = ContentRect(rect.right, rect.bottom);
            const float lower_chrome_height = SelectionChipFloats() ? 96.0f : 48.0f;
            const D2D1_RECT_F pill_rc = D2D1::RectF(content.left,
                (std::max)(content.top, content.bottom - lower_chrome_height * scale_),
                content.right, content.bottom);
            if (touches_damage(pill_rc)) {
                draw_chrome(8, GlassZoneId::FloatingPill, pill_rc,
                            GlassZoneRole::SidebarCard,
                            [&](const Theme& t) { DrawFloatingTaskPill(vm, rect, t); });
            }
        }
        if (!peek && !frame_partial_) DrawTrayCompareCard(vm, theme);
        if (!frame_partial_) DrawWorkspacePreview(vm, rect, theme);
    }

#ifdef PULSE_WINDOW_GLASS
    // G1: only request motion frames while an active text polarity/veil EMA is actually
    // interpolating — never spin for a throttled/in-flight live-stream luma refresh.
    if (glass_backdrop_active_ && !window_dragging_ && glass_luma_grid_.HasUnconvergedPolarity()) {
        RequestMotionFrame();
    }
#endif

    // 玻璃控件开着时（任何窗口效果），输入框都由父窗口画在玻璃上；否则子编辑框自己铺一块
    // editBrush（暗色 RGB 30,30,30），就是筛选框里的黑底。
    if (hosted_edit_draw_) hosted_edit_draw_(hosted_edit_owner_, (glass_text || (glass_style_.Active() && !IsHighContrast())) && !vm.safe_mode);

    // A tab dragged from another window over the content (multi-window M6d):
    // the area each of its panes would take. What the drop does is in the
    // hint beside the dragged tab (M7h).
    if (vm.content_drop) {
        const float radius = 8.0f * scale_;
        const float inset = 1.0f * scale_;
        for (const D2D1_RECT_F& area : vm.content_drop_rects) {
            MakeBrush(dc, WithAlpha(theme.accent, 0.16f), brAccent_);
            dc->FillRoundedRectangle(D2D1::RoundedRect(area, radius, radius), brAccent_.get());
            MakeBrush(dc, theme.accent, brAccent_);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(area.left + inset, area.top + inset,
                                                                   area.right - inset, area.bottom - inset),
                                                       radius, radius),
                                     brAccent_.get(), 2.0f * scale_);
        }
    }

    // The dragged tab (multi-window M7h): its window is hidden while it is
    // over this one, so it follows the cursor as a pill, and a hint below
    // says what letting go does. Both are capsules in the notification style
    // (M7i, toast redesign A): acrylic in the window's own theme.
    if (vm.drag_ghost.on) {
        const DragGhostView& ghost = vm.drag_ghost;
        IDWriteFactory2* const factory = compositor_->DwriteFactory();
        IDWriteTextFormat* const tabFmt = compositor_->TabFormat();
        IDWriteTextFormat* const fmt = compositor_->TextFormat();
        IDWriteTextFormat* const smallFmt = compositor_->SmallFormat();
        const SnackPalette pal = MakeSnackPalette(theme, IsHighContrast());
        const bool high_contrast = IsHighContrast();
        const D2D1_COLOR_F saved_bg = text_background_;
        text_background_ = pal.plate;
        const auto plate = [&](float x, float y, float w, float h, float r) {
            DrawSnackPlate(dc, D2D1::RectF(x, y, x + w, y + h), r, pal, scale_, high_contrast);
        };

        std::wstring panes;
        if (ghost.panes > 1) {
            wchar_t buffer[64]{};
            swprintf_s(buffer, pulse::l10n::Get(pulse::l10n::StringId::DropPaneCount).c_str(), ghost.panes);
            panes = buffer;
        }
        const float titleW = (std::min)(MeasureLayoutText(compositor_, factory, tabFmt, ghost.title), 220.0f * scale_);
        const float chipW = panes.empty() ? 0.0f : MeasureLayoutText(compositor_, factory, smallFmt, panes);
        const float pillH = 28.0f * scale_;
        const float pillR = pillH * 0.5f;
        const float pillW = 30.0f * scale_ + titleW + (chipW > 0.0f ? 7.0f * scale_ + chipW : 0.0f) + 13.0f * scale_;
        const float px = std::round((std::clamp)(ghost.x - 28.0f * scale_, rect.left, (std::max)(rect.left, rect.right - pillW)));
        const float py = std::round((std::clamp)(ghost.y - 14.0f * scale_, rect.top, (std::max)(rect.top, rect.bottom - pillH)));
        plate(px, py, pillW, pillH, pillR);
        DrawIconText(px + 10.0f * scale_, py, 16.0f * scale_, pillH, kIconFolder, L"[]", theme.icon_folder, 0.95f);
        MakeBrush(dc, pal.text, brText_);
        DrawTabTitle(compositor_, tabFmt, brText_.get(), ghost.title, px + 30.0f * scale_, py, titleW, pillH, scale_);
        if (chipW > 0.0f) {
            MakeBrush(dc, pal.accent, brText_);
            DrawTextRect(dc, smallFmt, brText_.get(), panes, px + 30.0f * scale_ + titleW + 7.0f * scale_, py,
                         chipW + 1.0f, pillH);
        }

        if (!ghost.hint.empty()) {
            // The hint in up to three runs: the part that names the spot (a
            // side, a tab number) in the accent color, then a quieter detail
            // after a thin divider.
            const size_t em_at = (std::min)(ghost.em_start, ghost.hint.size());
            const size_t em_len = (std::min)(ghost.em_length, ghost.hint.size() - em_at);
            const std::wstring before = ghost.hint.substr(0, em_at);
            const std::wstring em = ghost.hint.substr(em_at, em_len);
            const std::wstring after = ghost.hint.substr(em_at + em_len);
            const float beforeW = before.empty() ? 0.0f : MeasureLayoutText(compositor_, factory, fmt, before);
            const float emW = em.empty() ? 0.0f : MeasureLayoutText(compositor_, factory, fmt, em);
            const float afterW = after.empty() ? 0.0f : MeasureLayoutText(compositor_, factory, fmt, after);
            const float hintW = beforeW + emW + afterW;
            const float detailW = ghost.detail.empty() ? 0.0f : MeasureLayoutText(compositor_, factory, smallFmt, ghost.detail);
            const float divider = ghost.detail.empty() ? 0.0f : 17.0f * scale_;  // gap, 1 px line, gap
            const float bw = 28.0f * scale_ + hintW + divider + detailW;
            const float bh = 28.0f * scale_;
            const float br = bh * 0.5f;
            float bx = ghost.x + 14.0f * scale_, by = ghost.y + 22.0f * scale_;
            if (bx + bw > rect.right - 6.0f * scale_) bx = ghost.x - bw - 10.0f * scale_;
            if (by + bh > rect.bottom - 6.0f * scale_) by = ghost.y - bh - 22.0f * scale_;
            bx = std::round((std::max)(rect.left + 6.0f * scale_, bx));
            by = std::round((std::max)(rect.top + 6.0f * scale_, by));
            plate(bx, by, bw, bh, br);
            float tx = bx + 14.0f * scale_;
            if (!before.empty()) {
                MakeBrush(dc, pal.text, brText_);
                DrawTextRect(dc, fmt, brText_.get(), before, tx, by, beforeW + 1.0f, bh);
                tx += beforeW;
            }
            if (!em.empty()) {
                MakeBrush(dc, pal.accent, brText_);
                DrawTextRect(dc, fmt, brText_.get(), em, tx, by, emW + 1.0f, bh);
                tx += emW;
            }
            if (!after.empty()) {
                MakeBrush(dc, pal.text, brText_);
                DrawTextRect(dc, fmt, brText_.get(), after, tx, by, afterW + 1.0f, bh);
                tx += afterW;
            }
            if (!ghost.detail.empty()) {
                MakeBrush(dc, pal.divider, brStrokeCard_);
                const float lx = std::round(tx + 8.0f * scale_);
                dc->FillRectangle(D2D1::RectF(lx, by + 8.0f * scale_, lx + 1.0f, by + bh - 8.0f * scale_), brStrokeCard_.get());
                MakeBrush(dc, pal.text_secondary, brText_);
                DrawTextRect(dc, smallFmt, brText_.get(), ghost.detail, lx + 8.0f * scale_, by, detailW + 1.0f, bh);
            }
        }
        text_background_ = saved_bg;
    }

    // Match the drag ghost's separate action pill for external/native drags too.
    if (!vm.drag_badge.empty() && !DragVisualActive()) {
        const std::wstring here_format = l10n::Get(l10n::StringId::DragDropAlreadyHereFormat);
        const auto marker = here_format.find(L"%s");
        const bool cancel = vm.drag_badge == l10n::Get(l10n::StringId::DragHintReleaseCancel);
        const bool blocked = cancel || vm.drag_badge == l10n::Get(l10n::StringId::DragHintNoTarget) ||
            vm.drag_badge == l10n::Get(l10n::StringId::DragDropIntoSelf) ||
            (marker != std::wstring::npos && vm.drag_badge.starts_with(here_format.substr(0, marker)));
        const auto layout = LayoutDragFeedback(compositor_->DwriteFactory(), vm.drag_badge, scale_, blocked);
        const float bx = std::clamp(vm.drag_badge_x + 14 * scale_, rect.left + margin_,
            std::max(rect.left + margin_, rect.right - layout.width - margin_));
        const float by = std::clamp(vm.drag_badge_y + 12 * scale_, rect.top + margin_, rect.bottom - 24 * scale_ - margin_);
        MakeBrush(dc, theme.text, brText_);
        DrawDragFeedback(dc, brText_.get(), layout, bx, by, scale_, ThemeIsDark(theme), blocked,
            !vm.drag_badge_move, cancel, theme.accent, theme.accent_text);
    }

    if (vm.change_popover.visible) {
        const auto rc = ChangePopoverRect(vm.change_popover, rect, scale_);
        auto surface = theme;
        if (!DrawInFrameFlyout(rc, 8 * scale_, surface)) {
            MakeBrush(dc, theme.surface_flyout, brFillHover_);
            FillRoundedRect(dc, brFillHover_.get(), rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, 8 * scale_);
        }
        auto content = rc; content.left += 14 * scale_; content.right -= 14 * scale_;
        content.top += 10 * scale_; content.bottom -= 42 * scale_;
        size_t begin = 0;
        for (int line = 0; line < ChangePopoverLineCount(vm.change_popover) && begin < vm.change_popover.summary.size(); ++line) {
            const auto end = vm.change_popover.summary.find(L'\n', begin);
            auto line_rc = content; line_rc.top += line * 24 * scale_; line_rc.bottom = line_rc.top + 24 * scale_;
            painter_.DrawText(std::wstring_view(vm.change_popover.summary).substr(begin,
                end == std::wstring::npos ? end : end - begin), line_rc, compositor_->SmallFormat(), surface.text);
            if (end == std::wstring::npos) break;
            begin = end + 1;
        }
        content.top = rc.bottom - 38 * scale_; content.bottom = rc.bottom - 8 * scale_;
        painter_.DrawText(pulse::l10n::Get(pulse::l10n::StringId::ChangeView), content, compositor_->TextFormat(), surface.accent);
    }
    if (vm.address_editing && !vm.address_searching && !vm.address_suggestions.empty())
        DrawAddressSuggestions(vm, rect, theme);
    if (!vm.filter_tag_suggestions.empty()) DrawFilterTagSuggestions(vm, rect, theme);
    if (PaneLayoutControlsVisible(vm, embedded_ || !StatusBarShown())) {
        // pane_layout_mockup.html: .strip/.sbtn, .zstrip/.mcell, .peek, .gslot/.gcap.
        // Member brushes and the shared dash stroke: nothing is created per frame.
        const auto& c=vm.layout_controls;
        IDWriteTextFormat* const small_fmt=compositor_->SmallFormat();
        const auto strip=PaneLayoutStripBounds(vm,rect,scale_,compositor_->DwriteFactory(),small_fmt,status_height_);
        Theme plc_theme = theme;
        const bool plc_glass = glass_backdrop_active_ && !IsHighContrast();
        if (plc_glass) {
            const D2D1_RECT_F plc_rc = (strip.right > strip.left + 4.0f)
                ? D2D1::RectF((std::max)(rect.left, strip.left - 8.0f * scale_),
                              rect.bottom - status_height_,
                              (std::min)(rect.right, strip.right + 8.0f * scale_),
                              rect.bottom)
                : D2D1::RectF((std::max)(rect.left, rect.right - 220.0f * scale_),
                              rect.bottom - status_height_, rect.right, rect.bottom);
            const auto sb_m = glass_luma_grid_.SampleZonePx(
                plc_rc, rect, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 42);
            plc_theme = MakeGlassZoneTheme(glass_base_theme_, sb_m, true, GlassZoneRole::Chrome);
            ApplyZoneSurface(plc_theme, true, sb_m.recommended_veil_alpha);
        }
        struct PlcRestore {
            MainRenderer* self;
            const Theme* base;
            bool active;
            ~PlcRestore() { if (active) self->ApplyZoneSurface(*base, false, 0.0f); }
        } plc_restore{this, &theme, plc_glass};
        const bool plc_dark = ThemeIsDark(plc_theme);
        const MockupInk mk=MakeMockupInk(plc_theme, plc_dark);
        if(!paneHeaderStroke_.get())command_icons::CreateStrokeStyle(dc,&paneHeaderStroke_);
        if(!dashStroke_.get()) {
            ID2D1Factory* dash_factory=nullptr;dc->GetFactory(&dash_factory);
            if(dash_factory) {
                D2D1_STROKE_STYLE_PROPERTIES props{};props.dashStyle=D2D1_DASH_STYLE_DASH;
                dash_factory->CreateStrokeStyle(props,nullptr,0,&dashStroke_);dash_factory->Release();
            }
        }
        const auto text=[&](const std::wstring& value,D2D1_RECT_F r,const D2D1_COLOR_F& color,IDWriteTextFormat* fmt=nullptr) {
            MakeBrush(dc,color,brAccentText_);
            DrawGlassTextEndEllipsis(fmt?fmt:small_fmt,brAccentText_.get(),value,r.left,r.top,r.right-r.left,r.bottom-r.top);
        };
        const auto glyph=[&](command_icons::Icon icon,D2D1_RECT_F r,const D2D1_COLOR_F& color,float size=14.0f) {
            const D2D1_RECT_F icon_rc = command_icons::CenteredBounds(r,size*scale_);
            if (plc_glass && color.a >= 0.35f) {
                const auto prot = MakeGlassTextProtection(
                    GlassPerceivedLuma(color) > 0.55f, painter_.GlassVeilAlpha(), true);
                if (prot.active) {
                    D2D1_COLOR_F sh = prot.color;
                    sh.a *= std::clamp(color.a, 0.0f, 1.0f);
                    if (sh.a >= 0.015f) {
                        const float dy = prot.offset_y_dip * scale_;
                        MakeBrush(dc, sh, brGlassTextShadow_);
                        if (brGlassTextShadow_.get()) {
                            command_icons::Draw(dc, brGlassTextShadow_.get(), paneHeaderStroke_.get(), icon,
                                D2D1::RectF(icon_rc.left, icon_rc.top + dy, icon_rc.right, icon_rc.bottom + dy),
                                1, command_icons::kStroke);
                        }
                    }
                }
            }
            MakeBrush(dc,color,brAccentText_);
            command_icons::Draw(dc,brAccentText_.get(),paneHeaderStroke_.get(),icon,
                icon_rc,1,command_icons::kStroke);
        };
        const auto pictogram=[&](int preset,D2D1_RECT_F r,const D2D1_COLOR_F& color) {
            constexpr command_icons::Icon icons[] = {command_icons::Icon::SplitSingle, command_icons::Icon::Split,
                command_icons::Icon::SplitStacked, command_icons::Icon::SplitThree, command_icons::Icon::SplitFour};
            glyph(icons[std::clamp(preset,0,4)],r,color);
        };
        // .sbtn.on: accent-soft, accent ink, and the 2 DIP bar 9 DIP in from each side.
        const auto on_button=[&](D2D1_RECT_F button, const MockupInk& ink) {
            if (glass_style_.Widget(GlassWidget::Segment, button, {.selected = true}, plc_theme.accent)) return;
            painter_.FillRoundedRect(button,5*scale_,ink.accent_soft);
            painter_.FillRoundedRect({button.left+9*scale_,button.bottom-3*scale_,button.right-9*scale_,button.bottom-scale_},scale_,ink.accent_fg);
        };
        const auto draw_buttons=[&](D2D1_RECT_F r, bool floating) {
            // Inline the buttons sit on the status bar itself; only the hover
            // tray of a collapsed strip is a flyout.
            auto surface = plc_theme;
            if(floating) {
                DrawFlyoutShadow(dc,r,7*scale_,scale_,plc_dark);
                if (!DrawInFrameFlyout(r, 7*scale_, surface)) painter_.FillRoundedRect(r,7*scale_,surface.surface_flyout);
                painter_.StrokeRoundedRect(r,7*scale_,surface.stroke_card);
            }
            const auto ink_set = MakeMockupInk(surface, ThemeIsDark(surface));
            const float divider_x=std::round(r.left+140*scale_)+.5f,cy=(r.top+r.bottom)*.5f;
            MakeBrush(dc,surface.stroke_divider,brStrokeDivider_);
            dc->DrawLine({divider_x,cy-7*scale_},{divider_x,cy+7*scale_},brStrokeDivider_.get(),scale_);
            for(int i=0;i<7;++i) {
                const auto button=PaneLayoutButtonBounds(r,i,scale_);
                const bool hot=(i<5&&vm.hover_region==HitTestResult::PaneLayoutPreset&&vm.hover_control_index==i)||
                    (i==5&&vm.hover_region==HitTestResult::PaneLayoutCompare)||(i==6&&vm.hover_region==HitTestResult::PaneLayoutZoom);
                const bool enabled=i<5||(i==5?c.pane_names.size()==2:c.pane_names.size()>1);
                const bool on=i<5?i==c.preset:(i==5&&c.compare&&enabled);
                if(on)on_button(button, ink_set);
                else if(hot && enabled && !glass_style_.Draw(GlassPart::Hover, button, true))
                    painter_.FillRoundedRect(button,5*scale_,surface.fill_hover);
                const D2D1_COLOR_F ink=!enabled?WithAlpha(surface.text_secondary,surface.text_secondary.a*.35f):
                    on?ink_set.accent_fg:hot?surface.text:surface.text_secondary;
                if(i<5)pictogram(i,button,ink);
                else glyph(i==5?command_icons::Icon::Compare:command_icons::Icon::PaneExpand,button,ink);
            }
        };
        if(c.zoom_index>=0) {
            // .zstrip: the label pill, the mini-map, the restore button.
            const auto map=PaneLayoutMiniBounds(strip,scale_);
            const float cy=(strip.top+strip.bottom)*.5f;
            const auto badge=D2D1::RectF(strip.left,cy-11*scale_,map.left-6*scale_,cy+11*scale_);
            const bool words=badge.right-badge.left>=PaneZoomLabelWidth(scale_,compositor_->DwriteFactory(),small_fmt,true)-.5f;
            if (!glass_style_.Draw(GlassPart::Command, badge))
                painter_.FillRoundedRect(badge,11*scale_,mk.accent_soft);
            const float icon_left=words?badge.left+8*scale_:(badge.left+badge.right)*.5f-5*scale_;
            glyph(command_icons::Icon::PaneExpand,{icon_left,badge.top,icon_left+10*scale_,badge.bottom},mk.accent_fg,11.0f);
            if(words)text(l10n::Get(l10n::StringId::PaneZoomBadge),{badge.left+23*scale_,badge.top,badge.right-6*scale_,badge.bottom},mk.accent_fg);
            const auto cells=PaneLayoutCells(c.preset,map,2*scale_);
            for(size_t i=0;i<cells.size();++i) {
                const auto cell=cells[i];
                const bool expanded=static_cast<int>(i)==c.zoom_index;
                const bool hot=!expanded&&vm.hover_region==HitTestResult::PaneLayoutCell&&vm.hover_control_index==static_cast<int>(i);
                if(expanded||hot)painter_.FillRoundedRect(cell,3*scale_,expanded?mk.accent_fg:mk.accent_soft2);
                const float inset=.6f*scale_;
                MakeBrush(dc,expanded||hot?mk.accent_fg:mk.text3,brAccentText_);
                dc->DrawRoundedRectangle(D2D1::RoundedRect({cell.left+inset,cell.top+inset,cell.right-inset,cell.bottom-inset},3*scale_,3*scale_),
                    brAccentText_.get(),1.2f*scale_);
                if(static_cast<int>(i)==c.target_index) {
                    MakeBrush(dc,expanded?plc_theme.surface_card:mk.accent_fg,brAccentText_);
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cell.right-4*scale_,cell.top+4*scale_),2*scale_,2*scale_),brAccentText_.get());
                }
            }
            const auto restore=D2D1::RectF(strip.right-26*scale_,cy-11*scale_,strip.right,cy+11*scale_);
            const bool restore_hot=vm.hover_region==HitTestResult::PaneLayoutRestore;
            if(restore_hot && !glass_style_.Draw(GlassPart::Hover, restore, true))
                painter_.FillRoundedRect(restore,5*scale_,plc_theme.fill_hover);
            glyph(command_icons::Icon::PaneRestore,restore,restore_hot?plc_theme.text:plc_theme.text_secondary);
        } else if(c.compact) {
            // Two bands (v7): the current layout's icon and name; hovering opens the row as a tray.
            if(vm.hover_region==HitTestResult::PaneLayoutTray && !c.tray_open &&
               !glass_style_.Draw(GlassPart::Hover, strip, true))
                painter_.FillRoundedRect(strip,6*scale_,plc_theme.fill_hover);
            const auto icon=D2D1::RectF(strip.left+6*scale_,strip.top,strip.left+26*scale_,strip.bottom);
            pictogram(c.preset,icon,plc_theme.text_secondary);
            text(PaneLayoutName(c.preset),{icon.right+4*scale_,strip.top,strip.right-4*scale_,strip.bottom},plc_theme.text_secondary);
        } else if(PaneLayoutCollapsed(vm,strip,scale_)) {
            // .strip-collapsed: a small caret, then the current layout as an
            // .sbtn.on; hovering opens the full row as a tray.
            const float cy=(strip.top+strip.bottom)*.5f;
            const auto caret=D2D1::RectF(strip.left+scale_,strip.top,strip.left+13*scale_,strip.bottom);
            const auto button=D2D1::RectF(caret.right+scale_,cy-11*scale_,caret.right+27*scale_,cy+11*scale_);
            if(vm.hover_region==HitTestResult::PaneLayoutTray && !c.tray_open &&
               !glass_style_.Draw(GlassPart::Hover, strip, true))
                painter_.FillRoundedRect(strip,7*scale_,plc_theme.fill_hover);
            glyph(command_icons::Icon::ChevronLeft,caret,mk.text3,8.0f);
            on_button(button, mk);
            pictogram(c.preset,button,mk.accent_fg);
        } else draw_buttons(strip,false);
        // .strip::before: 1 DIP divider 10 DIP left of the buttons, 14 DIP tall.
        {
            const float x=std::round(strip.left-10*scale_)+.5f,cy=(strip.top+strip.bottom)*.5f;
            MakeBrush(dc,plc_theme.stroke_divider,brStrokeDivider_);
            dc->DrawLine(D2D1::Point2F(x,cy-7*scale_),D2D1::Point2F(x,cy+7*scale_),brStrokeDivider_.get(),scale_);
        }
        if(c.tray_open&&c.zoom_index<0)draw_buttons(PaneLayoutTrayBounds(strip,rect,scale_),true);
        if(c.preview_preset>=0&&c.preview_preset<5) {
            // .gslot: dashed accent outline on a faint wash, the pane name on a
            // flyout capsule; .gcap: what the switch does, at the bottom.
            const auto area=ContentRect(rect.right,rect.bottom);
            IDWriteTextFormat* const name_fmt=compositor_->TextFormat();
            const auto capsule=[&](const std::wstring& label,float cx,float cy,float limit,bool name) {
                IDWriteTextFormat* const fmt=name?name_fmt:small_fmt;
                const float pad=(name?12.0f:14.0f)*scale_;
                const float width=std::max(0.0f,std::min(limit,MeasureTextWidth(compositor_->DwriteFactory(),fmt,label)+pad*2));
                if(width<pad*2+8*scale_)return;
                const auto pill=D2D1::RectF(std::round(cx-width*.5f),std::round(cy-15*scale_),std::round(cx+width*.5f),std::round(cy+15*scale_));
                DrawFlyoutShadow(dc,pill,15*scale_,scale_,plc_dark);
                auto surface = plc_theme;
                if (!DrawInFrameFlyout(pill, 15*scale_, surface)) painter_.FillRoundedRect(pill,15*scale_,surface.surface_flyout);
                text(label,{pill.left+pad,pill.top,pill.right-pad,pill.bottom},name?surface.text:surface.text_secondary,fmt);
            };
            const auto cells=PaneLayoutCells(c.preview_preset,area,8*scale_);
            for(size_t i=0;i<cells.size();++i) {
                const auto cell=cells[i];
                painter_.FillRoundedRect(cell,8*scale_,WithAlpha(plc_theme.accent,plc_dark?.10f:.07f));
                MakeBrush(dc,mk.accent_fg,brAccentText_);
                const float inset=.75f*scale_;
                dc->DrawRoundedRectangle(D2D1::RoundedRect({cell.left+inset,cell.top+inset,cell.right-inset,cell.bottom-inset},8*scale_,8*scale_),
                    brAccentText_.get(),1.5f*scale_,dashStroke_.get());
            }
            for(size_t i=0;i<cells.size()&&i<c.preview_names.size();++i) {
                const auto cell=cells[i];
                auto name=c.preview_names[i];
                if(static_cast<int>(i)==c.preview_target_index) name+=L" · "+l10n::Get(l10n::StringId::PaneTargetBadge);
                capsule(name,(cell.left+cell.right)*.5f,(cell.top+cell.bottom)*.5f,cell.right-cell.left-24*scale_,true);
            }
            const l10n::StringId names[]={l10n::StringId::LayoutSingle,l10n::StringId::LayoutVertical,l10n::StringId::LayoutHorizontal,l10n::StringId::LayoutThree,l10n::StringId::LayoutFour};
            std::wstring note=l10n::Get(names[c.preview_preset]);
            const unsigned hidden=static_cast<unsigned>(c.pane_names.size()>cells.size()?c.pane_names.size()-cells.size():0);
            if(hidden){wchar_t caption[128]{};swprintf_s(caption,l10n::Get(l10n::StringId::LayoutPreviewHiddenFormat).c_str(),hidden);note+=L" · "+std::wstring(caption);}
            if(c.target_index>=0&&c.preview_target_index<0)note+=L" · "+l10n::Get(l10n::StringId::PaneTargetBadge)+L" · "+l10n::Get(l10n::StringId::Clear);
            if(c.compare&&cells.size()!=2)note+=L" · "+l10n::Get(l10n::StringId::LayoutPreviewCompareOff);
            capsule(note,(area.left+area.right)*.5f,area.bottom-29*scale_,(area.right-area.left)*.92f,false);
        }
        if(c.peek_index>=0&&static_cast<size_t>(c.peek_index)<c.pane_names.size()) {
            // .peek: 304 DIP flyout, radius 10, padding 10.
            const auto pop=PaneLayoutPeekBounds(strip,rect,scale_);const size_t i=static_cast<size_t>(c.peek_index);
            const bool dragging=!vm.drag_badge.empty();
            DrawFlyoutShadow(dc,pop,10*scale_,scale_,plc_dark);
            auto surface = plc_theme;
            if (!DrawInFrameFlyout(pop, 10*scale_, surface)) painter_.FillRoundedRect(pop,10*scale_,surface.surface_flyout);
            const auto peek_ink = MakeMockupInk(surface, ThemeIsDark(surface));
            painter_.StrokeRoundedRect(pop,10*scale_,surface.stroke_card);
            const bool target=static_cast<int>(i)==c.target_index;
            const float badge_w=target?MeasureTextWidth(compositor_->DwriteFactory(),small_fmt,l10n::Get(l10n::StringId::PaneTargetBadge))+14*scale_:0.0f;
            glyph(command_icons::Icon::Folder,{pop.left+10*scale_,pop.top+8*scale_,pop.left+26*scale_,pop.top+32*scale_},surface.icon_folder,16.0f);
            text(c.pane_names[i],{pop.left+32*scale_,pop.top+8*scale_,pop.right-16*scale_-badge_w,pop.top+32*scale_},surface.text,compositor_->TextFormat());
            if(target) {
                // .badge: 18 DIP, fully rounded, accent-soft.
                const auto badge=D2D1::RectF(pop.right-10*scale_-badge_w,pop.top+11*scale_,pop.right-10*scale_,pop.top+29*scale_);
                painter_.FillRoundedRect(badge,9*scale_,peek_ink.accent_soft);
                text(l10n::Get(l10n::StringId::PaneTargetBadge),{badge.left+7*scale_,badge.top,badge.right-6*scale_,badge.bottom},peek_ink.accent_fg);
            }
            if(i<c.pane_paths.size()) {
                text(c.pane_paths[i],{pop.left+32*scale_,pop.top+30*scale_,pop.right-78*scale_,pop.top+50*scale_},surface.text_secondary);
                if(i<c.pane_counts.size()) {
                    wchar_t count[80]{};swprintf_s(count,l10n::Get(l10n::StringId::ItemsCountFormat).c_str(),static_cast<unsigned>(c.pane_counts[i]));
                    const float count_w=std::min(70*scale_,MeasureTextWidth(compositor_->DwriteFactory(),small_fmt,count));
                    text(count,{pop.right-10*scale_-count_w,pop.top+30*scale_,pop.right-10*scale_,pop.top+50*scale_},peek_ink.text3);
                }
            }
            MakeBrush(dc,surface.stroke_divider,brStrokeDivider_);
            const float rule=std::round(pop.top+55*scale_)+.5f;
            dc->DrawLine({pop.left+10*scale_,rule},{pop.right-10*scale_,rule},brStrokeDivider_.get(),scale_);
            if(i<c.pane_previews.size())for(size_t j=0;j<std::min<size_t>(6,c.pane_previews[i].size());++j) {
                const float top=pop.top+(58+22*static_cast<float>(j))*scale_;
                const bool directory=i<c.pane_preview_dirs.size()&&j<c.pane_preview_dirs[i].size()&&c.pane_preview_dirs[i][j];
                glyph(directory?command_icons::Icon::Folder:command_icons::Icon::File,{pop.left+12*scale_,top,pop.left+28*scale_,top+22*scale_},
                    directory?surface.icon_folder:surface.text_secondary);
                const bool has_size=i<c.pane_preview_sizes.size()&&j<c.pane_preview_sizes[i].size()&&!c.pane_preview_sizes[i][j].empty();
                const float size_w=has_size?std::min(72*scale_,MeasureTextWidth(compositor_->DwriteFactory(),small_fmt,c.pane_preview_sizes[i][j])):0.0f;
                text(c.pane_previews[i][j],{pop.left+34*scale_,top,pop.right-16*scale_-size_w,top+22*scale_},surface.text);
                if(has_size)text(c.pane_preview_sizes[i][j],{pop.right-12*scale_-size_w,top,pop.right-12*scale_+1,top+22*scale_},peek_ink.text3);
            }
            // .pk-drop: 1.5 DIP dashed, radius 7; accent while files are dragged over it.
            const auto drop_box=D2D1::RectF(pop.left+10*scale_,pop.bottom-54*scale_,pop.right-10*scale_,pop.bottom-24*scale_);
            if(dragging)painter_.FillRoundedRect(drop_box,7*scale_,peek_ink.accent_soft);
            MakeBrush(dc,dragging?peek_ink.accent_fg:surface.stroke_card,brAccentText_);
            const float inset=.75f*scale_;
            dc->DrawRoundedRectangle(D2D1::RoundedRect({drop_box.left+inset,drop_box.top+inset,drop_box.right-inset,drop_box.bottom-inset},7*scale_,7*scale_),
                brAccentText_.get(),1.5f*scale_,dashStroke_.get());
            wchar_t drop[256]{};swprintf_s(drop,l10n::Get(l10n::StringId::PeekDropFormat).c_str(),c.pane_names[i].c_str());
            text(drop,{drop_box.left+10*scale_,drop_box.top,drop_box.right-8*scale_,drop_box.bottom},dragging?peek_ink.accent_fg:surface.text_secondary);
            text(l10n::Get(l10n::StringId::LayoutPeekHint),{pop.left+12*scale_,pop.bottom-24*scale_,pop.right-12*scale_,pop.bottom-4*scale_},peek_ink.text3);
        }
        MakeBrush(dc,plc_theme.accent_text,brAccentText_);
    }
    if (vm.status.history_open) {
        // drag_undo_mockup.html .hist: 440 DIP flyout, radius 10, the "现在"
        // line in accent, 28 DIP state circles, footer with the shortcuts.
        const auto card = UndoHistoryBounds(vm, rect, scale_, status_height_);
        auto surface = theme;
        const bool optical = DrawInFrameFlyout(card, 10 * scale_, surface);
        const bool hist_dark = ThemeIsDark(surface);
        const bool high_contrast = IsHighContrast();
        const auto history_plate = WithAlpha(high_contrast ? surface.bg : surface.surface_flyout, 1.0f);
        const auto history_text = high_contrast ? surface.text : OperationPlateInk(surface.text, history_plate);
        const auto history_secondary = high_contrast ? surface.text
            : OperationPlateInk(surface.text_secondary, history_plate);
        MockupInk mk = MakeMockupInk(surface, hist_dark);
        if (!high_contrast) mk.accent_fg = OperationPlateInk(mk.accent_fg, history_plate);
        if (!paneHeaderStroke_.get()) command_icons::CreateStrokeStyle(dc, &paneHeaderStroke_);
        MakeBrush(dc, history_text, brText_);
        MakeBrush(dc, history_secondary, brTextSecondary_);
        // An undone or non-undoable action is still useful information.
        MakeBrush(dc, history_secondary, brTextDisabled_);
        MakeBrush(dc, mk.accent_fg, brAccent_);
        MakeBrush(dc, surface.stroke_divider, brStrokeDivider_);
        IDWriteFactory2* const factory = compositor_->DwriteFactory();
        IDWriteTextFormat* const small_fmt = compositor_->SmallFormat();
        IDWriteTextFormat* const title_fmt = compositor_->FileNameFormat() ? compositor_->FileNameFormat() : small_fmt;
        if (!optical) {
            DrawFlyoutShadow(dc, card, 10 * scale_, scale_, hist_dark);
            painter_.FillRoundedRect(card, 10 * scale_, history_plate);
            painter_.StrokeRoundedRect(card, 10 * scale_, surface.stroke_card);
        } else if (!native_canvas) {
            // Desktop glass needs a scrim behind rows. The native flyout
            // already owns that tint; a second opaque fill erases its lens.
            painter_.FillRoundedRect(card, 10 * scale_, WithAlpha(history_plate, 0.93f));
        }
        const auto text = [&](const std::wstring& value, float x, float y, float width, ID2D1SolidColorBrush* brush,
                              IDWriteTextFormat* fmt = nullptr) {
            // Explicit DWrite layout clips within this surface and never samples the owner sheet.
            DrawTextEndEllipsis(dc, factory, fmt ? fmt : small_fmt, brush, value, x, y,
                                std::max(0.0f, width), 20 * scale_);
        };
        // .hh: the title on the left, the counts on the right, one line.
        const unsigned undo_count = static_cast<unsigned>(std::count_if(vm.status.history.begin(), vm.status.history.end(), [](const auto& row) { return row.supported && !row.undone; }));
        const unsigned redo_count = static_cast<unsigned>(std::count_if(vm.status.history.begin(), vm.status.history.end(), [](const auto& row) { return row.undone; }));
        wchar_t counts[128]{};
        swprintf_s(counts, l10n::Get(l10n::StringId::HistoryCounts).c_str(), undo_count, redo_count);
        const float inner = card.right - card.left - 28 * scale_;
        const float counts_w = std::min(inner * 0.6f, MeasureTextWidth(factory, small_fmt, counts));
        text(counts, card.right - 14 * scale_ - counts_w, card.top + 10 * scale_, counts_w + 1, brTextSecondary_.get());
        IDWriteTextFormat* const header_fmt = compositor_->HeaderFormat() ? compositor_->HeaderFormat() : small_fmt;
        text(l10n::Get(l10n::StringId::OpHistory), card.left + 14 * scale_, card.top + 10 * scale_, inner - counts_w - 12 * scale_, brText_.get(), header_fmt);
        dc->PushAxisAlignedClip(D2D1::RectF(card.left, card.top + 40 * scale_, card.right, card.bottom - 34 * scale_), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        bool now = false;
        const int hot = vm.hover_region == HitTestResult::UndoHistoryRow ? vm.hover_control_index : -1;
        for (size_t i = static_cast<size_t>(vm.status.history_offset); i < std::min<size_t>(vm.status.history_offset + 7, vm.status.history.size()); ++i) {
            const auto& row = vm.status.history[i];
            const float y = UndoHistoryRowTop(vm, card, i, scale_);
            if (i == 0 && row.undone && UndoHistoryUndoneSection(vm))
                text(l10n::Get(l10n::StringId::HistoryUndoneSection), card.left + 16 * scale_, y - 22 * scale_, inner, brTextDisabled_.get());
            if (!row.undone && !now) {
                // .hnow: an 8 DIP accent dot in a 3 DIP soft ring, the word,
                // then a 1.5 DIP accent rule at half strength.
                const float my = std::round(y - 12 * scale_);
                const auto dot = D2D1::Point2F(card.left + 18 * scale_, my);
                MakeBrush(dc, mk.accent_soft2, brFillSelected_);
                dc->FillEllipse(D2D1::Ellipse(dot, 7 * scale_, 7 * scale_), brFillSelected_.get());
                dc->FillEllipse(D2D1::Ellipse(dot, 4 * scale_, 4 * scale_), brAccent_.get());
                const std::wstring& now_label = l10n::Get(l10n::StringId::HistoryNow);
                const float now_w = MeasureTextWidth(factory, small_fmt, now_label);
                text(now_label, card.left + 30 * scale_, my - 10 * scale_, now_w + 1, brAccent_.get());
                brAccent_->SetOpacity(0.5f);
                dc->DrawLine(D2D1::Point2F(card.left + 38 * scale_ + now_w, my), D2D1::Point2F(card.right - 14 * scale_, my), brAccent_.get(), 1.5f * scale_);
                brAccent_->SetOpacity(1.0f);
                now = true;
            }
            const auto row_rect = D2D1::RectF(card.left + 8 * scale_, y, card.right - 8 * scale_, y + kUndoHistoryRowHeight * scale_);
            // .hrow.inrange: what "撤销到这里" would sweep (accent-soft), or
            // "重做到这里" (hover wash) for undone rows.
            const bool row_hot = hot == static_cast<int>(i);
            const bool in_range = hot >= 0 && static_cast<size_t>(hot) < vm.status.history.size() && row.supported &&
                row.undone == vm.status.history[hot].undone &&
                (row.undone ? i >= static_cast<size_t>(hot) : i <= static_cast<size_t>(hot));
            if ((row_hot || in_range) && !glass_style_.Widget(GlassWidget::MenuItem, row_rect,
                    {.hovered = row_hot, .selected = in_range},
                    in_range && !row.undone ? surface.accent : D2D1_COLOR_F{})) {
                if (in_range) painter_.FillRoundedRect(row_rect, 6 * scale_, row.undone ? surface.fill_hover : mk.accent_soft);
                if (row_hot) painter_.FillRoundedRect(row_rect, 6 * scale_, surface.fill_hover);
            }
            const float label_left = card.left + 52 * scale_;
            // .hic: accent-soft circle; undone: hover wash, tertiary ink; locked: danger.
            const auto center = D2D1::Point2F(card.left + 28 * scale_, y + 22 * scale_);
            const auto icon_rect = D2D1::RectF(center.x - 14 * scale_, center.y - 14 * scale_, center.x + 14 * scale_, center.y + 14 * scale_);
            MakeBrush(dc, !row.supported ? mk.danger_soft : row.undone ? surface.fill_hover : mk.accent_soft, brFillSelected_);
            dc->FillEllipse(D2D1::Ellipse(center, 14 * scale_, 14 * scale_), brFillSelected_.get());
            MakeBrush(dc, !row.supported ? mk.danger : row.undone ? mk.text3 : mk.accent_fg, brAccentText_);
            command_icons::Draw(dc, brAccentText_.get(), paneHeaderStroke_.get(), !row.supported ? command_icons::Icon::Lock :
                row.undone ? command_icons::Icon::Undo : command_icons::FromGlyph(row.icon_glyph),
                command_icons::CenteredBounds(icon_rect, 13 * scale_), 1, command_icons::kStroke);
            // .hrow .tm: the time at the right, replaced by the actions on hover.
            const float time_w = !row_hot && !row.time.empty() ? MeasureTextWidth(factory, small_fmt, row.time) : 0.0f;
            if (time_w > 0.0f) text(row.time, card.right - 16 * scale_ - time_w, y + 12 * scale_, time_w + 1, brTextDisabled_.get());
            const float actions_width = row_hot ? (row.elsewhere ? 166.0f : 111.0f) * scale_ : 14 * scale_ + (time_w > 0.0f ? time_w + 12 * scale_ : 0.0f);
            const float label_width = std::max(0.0f, card.right - label_left - actions_width);
            auto* title_ink = row.undone ? brTextDisabled_.get() : !row.supported ? brTextSecondary_.get() : brText_.get();
            text(row.label, label_left, y + 3 * scale_, label_width, title_ink, title_fmt);
            if (row.undone) {
                const float strike_width = std::min(label_width, MeasureTextWidth(factory, title_fmt, row.label));
                const float sy = std::round(y + 13 * scale_) + 0.5f;
                dc->DrawLine(D2D1::Point2F(label_left, sy), D2D1::Point2F(label_left + strike_width, sy), brTextDisabled_.get(), scale_);
            }
            text(row.detail, label_left, y + 21 * scale_, label_width, brTextSecondary_.get());
            if (row_hot && vm.hover_sub_index >= 0 && vm.hover_sub_index <= 1) {
                const bool locate = vm.hover_sub_index == 1;
                const D2D1_RECT_F action{card.right - (locate ? 160 : 105) * scale_, y + 9 * scale_,
                                          card.right - (locate ? 110 : 10) * scale_, y + 35 * scale_};
                if (!glass_style_.Widget(GlassWidget::Quiet, action, {.hovered = true}))
                    painter_.FillRoundedRect(action, 4 * scale_, surface.fill_pressed);
            }
            if (row_hot) {
                auto* action_ink = row.supported ? brAccent_.get() : brTextDisabled_.get();
                const auto action_icon = [&](command_icons::Icon glyph, float x, bool mirror) {
                    D2D1_MATRIX_3X2_F original; dc->GetTransform(&original);
                    const auto box = D2D1::RectF(x, y + 15 * scale_, x + 14 * scale_, y + 29 * scale_);
                    if (mirror) dc->SetTransform(D2D1::Matrix3x2F::Scale(-1, 1, D2D1::Point2F(x + 7 * scale_, y + 22 * scale_)) * original);
                    command_icons::Draw(dc, action_ink, paneHeaderStroke_.get(), glyph, box, 1, command_icons::kStroke);
                    dc->SetTransform(original);
                };
                if (row.elsewhere) {
                    action_icon(command_icons::Icon::FolderOpen, card.right - 158 * scale_, false);
                    text(l10n::Get(l10n::StringId::OpLocateShort), card.right - 140 * scale_, y + 12 * scale_, 32 * scale_, brAccent_.get());
                }
                action_icon(row.supported ? command_icons::Icon::Undo : command_icons::Icon::Lock, card.right - 103 * scale_, row.undone);
                text(l10n::Get(!row.supported ? l10n::StringId::HistoryLocked : row.undone ? l10n::StringId::HistoryRedoTo : l10n::StringId::HistoryUndoTo),
                     card.right - 85 * scale_, y + 12 * scale_, 75 * scale_, action_ink);
            }
        }
        dc->PopAxisAlignedClip();
        if (vm.status.history.empty()) text(l10n::Get(l10n::StringId::HistoryEmpty), card.left + 14 * scale_, card.top + 45 * scale_, inner, brTextSecondary_.get());
        // .hfoot: hairline, the hint on the left, the two shortcuts as keys on the right.
        const float rule = std::round(card.bottom - 32 * scale_) + 0.5f;
        dc->DrawLine(D2D1::Point2F(card.left + 14 * scale_, rule), D2D1::Point2F(card.right - 14 * scale_, rule), brStrokeDivider_.get(), scale_);
        const std::wstring keys[] = {L"Ctrl+Z", L"Ctrl+Y"};
        float key_x = card.right - 14 * scale_;
        const float key_top = card.bottom - 25 * scale_, key_bottom = card.bottom - 9 * scale_;
        for (int k = 1; k >= 0; --k) {
            const float key_w = MeasureTextWidth(factory, small_fmt, keys[k]) + 10 * scale_;
            const auto key = D2D1::RectF(key_x - key_w, key_top, key_x, key_bottom);
            if (!glass_style_.Widget(GlassWidget::Track, key, {})) {
                painter_.FillRoundedRect(key, 4 * scale_, surface.fill_hover);
                painter_.StrokeRoundedRect(key, 4 * scale_, surface.stroke_card);
            }
            text(keys[k], key.left + 5 * scale_, key.top - 2 * scale_, key_w - 9 * scale_, brTextSecondary_.get());
            key_x = key.left - 4 * scale_;
        }
        text(l10n::Get(l10n::StringId::HistoryFooter), card.left + 14 * scale_, card.bottom - 27 * scale_,
             key_x - card.left - 22 * scale_, brTextDisabled_.get());
        MakeBrush(dc, theme.accent, brAccent_);
        MakeBrush(dc, theme.fill_selected, brFillSelected_);
    }
    if (vm.teach.visible && vm.drag_badge.empty()) DrawTeachBubble(vm, rect, theme);
    if (!vm.status.history_open && !vm.change_popover.visible && vm.drag_badge.empty() && !vm.tooltip_text.empty() &&
        !group_wheel_.Visible() && !window_switcher_.IsOpen() && !tab_mru_.IsOpen() && !window_overview_.IsOpen()) {
        DrawTooltip(vm, rect, theme);
    }
    const auto optical_plate = [this](const D2D1_RECT_F& r, float radius, Theme& t, float opacity) {
        return DrawInFrameFlyout(r, radius, t, opacity);
    };
    if (group_wheel_.Visible())
        group_wheel_.Draw(dc, compositor_->DwriteFactory(), compositor_->TextFormat(), theme, &painter_, optical_plate);
    if (window_overview_.IsOpen())
        window_overview_.Draw(dc, compositor_->DwriteFactory(), compositor_->TextFormat(), theme);
    if (window_switcher_.IsOpen())
        window_switcher_.Draw(dc, compositor_->DwriteFactory(), compositor_->TextFormat(), theme, optical_plate, &glass_style_);
    if (tab_mru_.IsOpen())
        tab_mru_.Draw(dc, compositor_->DwriteFactory(), compositor_->TextFormat(), theme, optical_plate, &glass_style_);

    frame_perf_.render_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - perf_start).count());

}

ID2D1Bitmap* MainRenderer::LogoBitmap() {
    ID2D1DeviceContext* dc = compositor_ ? compositor_->Dc() : nullptr;
    if (!dc) return nullptr;
    if (logo_bitmap_.get() && logo_dc_ == dc && std::abs(logo_scale_ - scale_) <= 0.001f) {
        return logo_bitmap_.get();
    }
    logo_bitmap_.reset();
    logo_dc_ = nullptr;
    // Decode at the on-screen size (24 DIP), scaling down from the nearest larger
    // frame: the small frames are pixel-fitted, and a 2x decode would blur them.
    const int px = std::max(16, static_cast<int>(24.0f * scale_ + 0.5f));
    HICON icon = nullptr;
    if (FAILED(LoadIconWithScaleDown(ResourceModule(), MAKEINTRESOURCEW(IDI_PULSE), px, px, &icon)) ||
        !icon) {
        return nullptr;
    }
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> wicBitmap;
    ComPtr<IWICFormatConverter> converter;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateBitmapFromHICON(icon, &wicBitmap)) &&
        SUCCEEDED(wic->CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(wicBitmap.get(), GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.0,
                                        WICBitmapPaletteTypeMedianCut))) {
        dc->CreateBitmapFromWicBitmap(converter.get(), nullptr, &logo_bitmap_);
    }
    DestroyIcon(icon);
    if (logo_bitmap_.get()) {
        logo_dc_ = dc;
        logo_scale_ = scale_;
    }
    return logo_bitmap_.get();
}

void MainRenderer::DrawTitleBar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& in_theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    const bool glass_mode = painter_.GlassMode();
    const float y = 0.0f;
    const float h = TitleControlsHeight();
    const float right = rect.right;
    const float ctrlW = CaptionCellDip(glass_style_.Active() && !IsHighContrast()) * scale_;
    const TitleChrome chrome = MakeTitleChrome(right, scale_, h, ui_chrome_.title_buttons, CaptionCellDip(glass_style_.Active() && !IsHighContrast()));

    Theme theme = in_theme;
    bool dark_ui = ThemeIsDark(theme);
    GlassBackdropZoneMetrics right_glass_m{};
    const float saved_glass_veil = painter_.GlassVeilAlpha();
    if (glass_mode && !IsHighContrast()) {
        const float split_x = chrome.group_left > rect.left + 8.0f * scale_
            ? chrome.group_left : (rect.left + rect.right) * 0.5f;
        const float left_span_r = (std::min)(split_x, rect.left + 380.0f * scale_);
        const auto left_m = glass_luma_grid_.SampleZonePx(
            D2D1::RectF(rect.left, 0.0f, (std::max)(rect.left + 1.0f, left_span_r), h),
            frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 9);
        right_glass_m = glass_luma_grid_.SampleZonePx(
            D2D1::RectF(split_x, 0.0f, rect.right, h),
            frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 10);
        theme = MakeGlassZoneTheme(glass_base_theme_, left_m, true, GlassZoneRole::Chrome);
        dark_ui = ThemeIsDark(theme);
        ApplyZoneSurface(theme, true, left_m.recommended_veil_alpha);
    }
    struct TitleGlassRestore {
        MainRenderer* self;
        const Theme* base;
        float veil;
        bool active;
        ~TitleGlassRestore() {
            if (active) self->ApplyZoneSurface(*base, true, veil);
        }
    } title_glass_restore{this, &in_theme, saved_glass_veil, glass_mode && !IsHighContrast()};

    const float brand_width = TitleBrandWidth(vm, right);
    // Product mark: the packaged app icon; the monogram is the fallback.
    float x = (brand_width <= 54.0f*scale_ ? 2.0f : 12.0f) * scale_ + (panel_cards_through_ ? gap_ : 0.0f);
    const float mark = 24.0f * scale_;
    const float markY = (h - mark) * 0.5f;
    const D2D1_RECT_F toggleRc = SidebarToggleRect(right);
    const bool hasToggle = toggleRc.right > toggleRc.left;
    if (hasToggle) {
        DrawButton(toggleRc, theme,
            IsHovered(vm, HitTestResult::SidebarToggle) ? theme.fill_hover : kTransparent,
            L"", L"", theme.text_secondary, true, true);
        const float cx = (toggleRc.left + toggleRc.right) * 0.5f;
        const float cy = (toggleRc.top + toggleRc.bottom) * 0.5f;
        const float stroke = 1.25f * scale_;
        const auto frame = D2D1::RectF(cx - 7.5f * scale_, cy - 6.5f * scale_,
                                     cx + 7.5f * scale_, cy + 6.5f * scale_);
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(frame, 2.75f * scale_, 2.75f * scale_),
                                 brTextSecondary_.get(), stroke);
        const bool expanded = !(user_sidebar_collapsed_ || SidebarAutoCollapsed(right)) || SidebarPeekVisible(right);
        // The glyph's column stands on the side the sidebar docks to.
        const float column = (expanded ? 5.0f : 3.75f) * scale_;
        const float divider = SidebarOnRight() ? frame.right - column : frame.left + column;
        const float inset = expanded ? 0.0f : 3.25f * scale_;
        dc->DrawLine({divider, frame.top + inset}, {divider, frame.bottom - inset},
                     brTextSecondary_.get(), stroke);
        if (!expanded) {
            for (float edge : {frame.top + inset, frame.bottom - inset})
                dc->FillEllipse(D2D1::Ellipse({divider, edge}, stroke * 0.5f, stroke * 0.5f),
                                brTextSecondary_.get());
        }
    }
    if (hasToggle && (user_sidebar_collapsed_ || SidebarAutoCollapsed(right)) && (BrandAligned() || embedded_)) {
        // Rail: the toggle stands in for the brand mark.
    } else if (ID2D1Bitmap* logo = LogoBitmap()) {
        // 1:1 on whole pixels so the pixel-fitted frame stays sharp.
        const D2D1_SIZE_U ls = logo->GetPixelSize();
        const float lx = std::round(x + (mark - static_cast<float>(ls.width)) * 0.5f);
        const float ly = std::round(markY + (mark - static_cast<float>(ls.height)) * 0.5f);
        dc->DrawBitmap(logo, D2D1::RectF(lx, ly, lx + static_cast<float>(ls.width), ly + static_cast<float>(ls.height)),
                       1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
    } else {
        MakeBrush(dc, theme.accent, brAccent_);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + mark * 0.5f, markY + mark * 0.5f),
                                      mark * 0.5f, mark * 0.5f), brAccent_.get());
        ComPtr<IDWriteTextFormat> markFmt;
        typography::CreateTextFormat(compositor_->DwriteFactory(),
            {typography::FontRole::Display, 11.0f * scale_, DWRITE_FONT_WEIGHT_SEMI_BOLD},
            &markFmt);
        if (markFmt.get()) {
            markFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            markFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            MakeBrush(dc, theme.accent_text, brAccentText_);
            DrawTextRect(dc, markFmt.get(), brAccentText_.get(), L"P", x, markY, mark, mark);
        }
    }
    PULSE_SCENE_MARK("scene_title_logo");
    x += mark + 8.0f * scale_;
    const float brandRight = (std::min)(brand_width - 12.0f * scale_, toggleRc.left - 4.0f * scale_);
    const float nameWidth = MeasureLayoutText(compositor_, compositor_->DwriteFactory(),
        compositor_->HeaderFormat(), L"Pulse");
    PULSE_SCENE_MARK("scene_title_measure");
    const WindowIdentityGeometry identity = WindowIdentityLayout(vm, right);
    if (identity.hit.right > identity.hit.left && !identity.compact) {
        // Multi-window M7c: this window's dot and name instead of the product name.
        if (IsHovered(vm, HitTestResult::WindowIdentity)) {
            MakeBrush(dc, theme.fill_hover, brFillHover_);
            const float radius = theme.radius_control * scale_;
            dc->FillRoundedRectangle(D2D1::RoundedRect(identity.hit, radius, radius), brFillHover_.get());
        }
        MakeBrush(dc, HexColor(vm.window_identity_rgb), brAccent_);
        dc->FillEllipse(D2D1::Ellipse(identity.dot, identity.dot_radius, identity.dot_radius), brAccent_.get());
        const float text_x = identity.hit.left + 22.0f * scale_;
        MakeBrush(dc, theme.text, brText_);
        DrawTextEndEllipsis(compositor_, compositor_->HeaderFormat(), brText_.get(),
                            vm.window_identity_name, text_x, 0.0f, identity.hit.right - 6.0f * scale_ - text_x, h);
    } else if (title_brand_name_ && x + nameWidth <= brandRight) {
        MakeBrush(dc, theme.text, brText_);
        DrawTextRect(dc, compositor_->HeaderFormat(), brText_.get(), L"Pulse",
            x, 0.0f, nameWidth + 1.0f * scale_, h);
    }

    PULSE_SCENE_MARK("scene_title_brand");
    if (identity.compact && identity.hit.right > identity.hit.left) {
        // M7c on the rail: the window's dot on the corner of the mark (or of
        // the toggle), ringed in the title bar's color so it stands apart.
        MakeBrush(dc, theme.surface_title, brAccent_);
        dc->FillEllipse(D2D1::Ellipse(identity.dot, identity.dot_radius + 1.5f * scale_,
                                      identity.dot_radius + 1.5f * scale_), brAccent_.get());
        MakeBrush(dc, HexColor(vm.window_identity_rgb), brAccent_);
        dc->FillEllipse(D2D1::Ellipse(identity.dot, identity.dot_radius, identity.dot_radius), brAccent_.get());
    }
    const TabStripMetrics strip = ComputeTabStrip(vm, rect.right);
    const float tabH = strip.h;
    const float tabY = strip.y;
    // part: 0 = whole tab, 1 = background only (the gliding active plate),
    // 2 = content only (over a plate drawn elsewhere). w_override >= 0
    // replaces the slot width (the plate between two slot widths).
    auto drawTab = [&](size_t i, float left, bool raised, int part, float w_override) {
        const bool active = vm.tabs[i].active;
        const bool pinned = vm.tabs[i].pinned;
        const float tabW = w_override >= 0.0f ? w_override : strip.Width(vm, i);
        const bool hovered = IsHovered(vm, HitTestResult::Tab, static_cast<int>(i)) ||
                             IsHovered(vm, HitTestResult::TabClose, static_cast<int>(i));
        if (!strip.item_rects.empty() && strip.Width(vm, i) <= 0.0f) return;
        const bool connect = (active || raised) && (strip.item_rects.empty() || strip.ItemRect(vm, i).bottom + 12.0f * scale_ >= title_bar_height_);
        ChromeTabShape shape;
        shape.top_radius = (strip.item_rects.empty() ? theme.radius_control : 8.0f) * scale_;
        // Concentric with the neighboring inactive tab: outer radius = inner + gap.
        shape.bottom_radius = shape.top_radius + control_gap_;
        shape.connect_bottom = connect;
        const float tabY = strip.ItemRect(vm, i).top;
        const float tabTop = tabY;
        // Use the same sheet edge for both opacity modes; overlap shifts the arc center.
        const float rowBottom = strip.item_rects.empty() ? h : connect ? title_bar_height_ : tabY + tabH;
        const float tabBottom = connect ? std::round(rowBottom)
                                        : (std::round(rowBottom) - (strip.item_rects.empty() ? control_gap_ : 0.0f));
        const D2D1_RECT_F tabRc = D2D1::RectF(left, tabTop, left + tabW, tabBottom);
        const bool style_b = vm.tab_active_style == 1;
        auto vertical = [&](const D2D1_GRADIENT_STOP* stops, UINT32 n) {
            ComPtr<ID2D1GradientStopCollection> collection;
            ComPtr<ID2D1LinearGradientBrush> brush;
            if (FAILED(dc->CreateGradientStopCollection(stops, n, &collection)) ||
                FAILED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties({0.0f, tabRc.top}, {0.0f, tabRc.bottom}),
                    collection.get(), &brush)))
                return ComPtr<ID2D1LinearGradientBrush>();
            return brush;
        };
        const D2D1_COLOR_F active_tint = vm.tabs[i].color_rgb ? HexColor(vm.tabs[i].color_rgb) : theme.accent;
        // Set when the active tab is a glass pill of the app theme: its title
        // takes the pill's ink, not the wallpaper zone's (white on a pale pill).
        bool kit_tab = false;
        // 主题弹窗 › 微调 › 标签页 (theme_look.h): 卡片 is the joined tab below;
        // 下划线 leaves the active tab open with an accent line along its foot;
        // 胶囊 floats every tab as a 30 DIP pill, the active one a raised card.
        const float r = shape.top_radius;
        const LookTabs requested_tabs = IsHighContrast() ? LookTabs::Card : CurrentLookTabs();
        const LookTabs tab_look = glass_style_.Active() && requested_tabs == LookTabs::Card
            ? LookTabs::Pill : requested_tabs;
        if (tab_look != LookTabs::Card) {
            if (part != 2) {
                const D2D1_COLOR_F line_ink = (!vm.window_active) ? theme.text_disabled
                    : vm.tabs[i].color_rgb ? HexColor(vm.tabs[i].color_rgb)
                    : glass_mode ? GlassAccentInk(theme.accent, dark_ui)
                    : vm.dark ? MixColor(theme.accent, HexColor(0xFFFFFF), 0.22f) : theme.accent;
                if (tab_look == LookTabs::Pill) {
                    const float height = glass_style_.Active() ? 40.0f : 30.0f;
                    const float ph = std::max(0.0f, std::min(height * scale_, tabH - 4.0f * scale_));
                    const float py = std::round(tabY + (tabH - ph) * 0.5f);
                    const D2D1_RECT_F pill = D2D1::RectF(left + scale_, py, left + tabW - scale_, py + ph);
                    const auto rr = D2D1::RoundedRect(pill, ph * 0.5f, ph * 0.5f);
                    if (active || raised) {
                        if (glass_style_.Draw(GlassPart::Tab, pill, hovered)) {
                            kit_tab = !IsHighContrast();
                            // Keep a user-coloured tab identifiable when it becomes
                            // active, with no extra width or change to drag targets.
                            if (vm.tabs[i].color_rgb && pill.right - pill.left > 16.0f * scale_) {
                                const float mid = (pill.left + pill.right) * 0.5f;
                                const float half = std::min(16.0f * scale_, (pill.right - pill.left) * 0.22f);
                                painter_.FillRoundedRect({mid - half, pill.bottom - 4 * scale_, mid + half,
                                                          pill.bottom - 2 * scale_}, scale_, line_ink);
                            }
                        } else {
                            MakeBrush(dc, WithAlpha(HexColor(0x000000), dark_ui ? 0.22f : 0.07f), brFillPressed_);
                            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pill.left, pill.top + scale_, pill.right, pill.bottom + scale_),
                                                                       ph * 0.5f, ph * 0.5f), brFillPressed_.get());
                            MakeBrush(dc, glass_mode ? theme.tab_active_bg : theme.surface_card, brFillSelected_);
                            dc->FillRoundedRectangle(rr, brFillSelected_.get());
                            MakeBrush(dc, theme.stroke_card, brStrokeCard_);
                            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pill.left + 0.5f * scale_, pill.top + 0.5f * scale_,
                                                                                   pill.right - 0.5f * scale_, pill.bottom - 0.5f * scale_),
                                                                       ph * 0.5f, ph * 0.5f), brStrokeCard_.get(), scale_);
                        }
                    } else if (hovered || vm.tabs[i].color_rgb) {
                        const bool lens = hovered && glass_style_.Draw(GlassPart::Hover, pill, true);
                        if (!lens || vm.tabs[i].color_rgb) {
                            D2D1_COLOR_F tint = vm.tabs[i].color_rgb ? HexColor(vm.tabs[i].color_rgb) : theme.fill_hover;
                            if (vm.tabs[i].color_rgb) tint.a *= hovered ? 0.16f : 0.10f;
                            MakeBrush(dc, tint, brFillHover_);
                            dc->FillRoundedRectangle(rr, brFillHover_.get());
                        }
                    }
                } else {
                    const float foot = std::round(connect ? title_bar_height_ : tabY + tabH);
                    if (!active && (hovered || vm.tabs[i].color_rgb)) {
                        D2D1_COLOR_F tint = vm.tabs[i].color_rgb ? HexColor(vm.tabs[i].color_rgb) : theme.fill_hover;
                        if (vm.tabs[i].color_rgb) tint.a *= hovered ? 0.16f : 0.10f;
                        MakeBrush(dc, tint, brFillHover_);
                        const D2D1_RECT_F plate = D2D1::RectF(left + 2.0f * scale_, tabY + 4.0f * scale_,
                                                              left + tabW - 2.0f * scale_, tabY + tabH - 4.0f * scale_);
                        dc->FillRoundedRectangle(D2D1::RoundedRect(plate, 6.0f * scale_, 6.0f * scale_), brFillHover_.get());
                    }
                    if (active || raised) {
                        const float lw = std::max(0.0f, tabW - 20.0f * scale_);
                        MakeBrush(dc, line_ink, brAccent_);
                        if (lw > 0.0f)
                            FillRoundedRect(dc, brAccent_.get(), std::round(left + 10.0f * scale_), foot - 2.0f * scale_,
                                            lw, 2.0f * scale_, 1.0f * scale_);
                    }
                }
                if (vm.tabs[i].flash > 0.0f) {
                    MakeBrush(dc, WithAlpha(theme.accent, (dark_ui ? 0.34f : 0.26f) * vm.tabs[i].flash), brFillHover_);
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left + scale_, tabY + 3.0f * scale_,
                                                                           left + tabW - scale_, tabY + tabH - 3.0f * scale_),
                                                               6.0f * scale_, 6.0f * scale_), brFillHover_.get());
                }
            }
        } else {
            if (part == 2) {
                // Content over a plate drawn elsewhere.
            } else if (raised) {
                D2D1_RECT_F shadow = tabRc;
                shadow.left += 1.0f * scale_;
                shadow.top += 2.0f * scale_;
                shadow.right -= 1.0f * scale_;
                shadow.bottom += 1.0f * scale_;
                MakeBrush(dc, D2D1::ColorF(0.0f, 0.0f, 0.0f, dark_ui ? 0.14f : 0.08f), brFillPressed_);
                FillChromeTab(dc, brFillPressed_.get(), shadow, shape);
                MakeBrush(dc, glass_mode ? theme.tab_active_bg : WithAlpha(theme.surface_sheet, sheet_alpha_), brFillSelected_);
                FillChromeTab(dc, brFillSelected_.get(), tabRc, shape);
            } else if (active) {
                if (!strip.item_rects.empty() && !connect) {
                    MakeBrush(dc,WithAlpha(HexColor(0x000000),0.08f),brFillPressed_);
                    const auto shadow=D2D1::RectF(tabRc.left,tabRc.top+2*scale_,tabRc.right,tabRc.bottom+2*scale_);
                    FillChromeTab(dc,brFillPressed_.get(),shadow,shape);
                }
                if (connect && !IsHighContrast() && !style_b) {
                    // tab_active_mockup C: a soft halo lifts the tab off the title
                    // bar. Stacked widenings stand in for a blur; the bottom stays
                    // on the sheet edge, so the toolbar row below is never darkened.
                    for (int k = 3; k >= 1; --k) {
                        const float grow = static_cast<float>(k) * scale_;
                        ChromeTabShape halo = shape;
                        halo.top_radius += grow;
                        MakeBrush(dc, dark_ui ? WithAlpha(HexColor(0x000000), glass_mode ? 0.10f : 0.12f)
                                              : WithAlpha(HexColor(0x303B50), 0.03f), brFillPressed_);
                        FillChromeTab(dc, brFillPressed_.get(),
                                      D2D1::RectF(tabRc.left - grow, tabRc.top - grow, tabRc.right + grow, tabRc.bottom), halo);
                    }
                }
                // pane_layout_mockup .tab.on: the sheet itself in both themes, so
                // the tab runs into the content below with no seam (a white plate
                // stood out against the light sheet). In Liquid Glass mode sheet_alpha_
                // is 0, so render the translucent elevated glass tab chip directly.
                const D2D1_COLOR_F active_fill = glass_mode
                    ? theme.tab_active_bg
                    : (connect ? WithAlpha(theme.surface_sheet, sheet_alpha_) : theme.surface_card);
                MakeBrush(dc, active_fill, brFillSelected_);
                FillChromeTab(dc, brFillSelected_.get(), tabRc, shape);
            } else {
                // Grouped tabs get a tinted body; ungrouped keep the stock look.
                const bool has_color = vm.tabs[i].color_rgb != 0;
                if (has_color) {
                    D2D1_COLOR_F tint = HexColor(vm.tabs[i].color_rgb);
                    tint.a *= hovered ? 0.18f : 0.11f;
                    MakeBrush(dc, tint, brFillHover_);
                } else {
                    MakeBrush(dc, hovered ? theme.fill_hover : kTransparent, brFillHover_);
                }
                FillChromeTab(dc, brFillHover_.get(), tabRc, shape);
            }
            if (active && !strip.item_rects.empty() && !connect && part != 2) {
                if (style_b && !IsHighContrast() && vm.window_active) {
                    const D2D1_GRADIENT_STOP stops[] = {{0.0f, WithAlpha(active_tint, dark_ui ? 0.30f : 0.24f)},
                                                        {1.0f, WithAlpha(active_tint, 0.0f)}};
                    if (auto wash = vertical(stops, 2); wash.get()) FillChromeTab(dc, wash.get(), tabRc, shape);
                }
                MakeBrush(dc, (style_b && !IsHighContrast() && vm.window_active) ? WithAlpha(active_tint, 0.45f) : theme.stroke_card, brStrokeCard_);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(tabRc, 8 * scale_, 8 * scale_), brStrokeCard_.get(), scale_);
            }
            if ((active || raised) && connect && part != 2 && !IsHighContrast()) {
                const float edge_w = (std::max)(1.0f, std::round(scale_));
                if (active && !raised && style_b) {
                    // tab_active_mockup B: full-height accent gradient fill fading into the
                    // sheet below, plus a fading accent border (neutral on unfocused windows).
                    if (vm.window_active) {
                        const D2D1_GRADIENT_STOP stops[] = {{0.0f, WithAlpha(active_tint, dark_ui ? 0.30f : 0.24f)},
                                                            {1.0f, WithAlpha(active_tint, 0.0f)}};
                        if (auto wash = vertical(stops, 2); wash.get()) FillChromeTab(dc, wash.get(), tabRc, shape);
                        const D2D1_GRADIENT_STOP edge_stops[] = {{0.0f, WithAlpha(active_tint, 0.55f)},
                                                                 {0.55f, WithAlpha(active_tint, 0.40f)},
                                                                 {0.95f, WithAlpha(active_tint, 0.0f)}};
                        if (auto fade = vertical(edge_stops, 3); fade.get())
                            StrokeChromeTabEdge(dc, fade.get(), tabRc, shape, edge_w);
                    } else {
                        const D2D1_COLOR_F edge = dark_ui ? HexColor(0xFFFFFF) : HexColor(0x303B50);
                        const float edge_a = dark_ui ? 0.14f : 0.15f;
                        const D2D1_GRADIENT_STOP edge_stops[] = {{0.0f, WithAlpha(edge, edge_a)},
                                                                 {0.60f, WithAlpha(edge, edge_a)},
                                                                 {0.95f, WithAlpha(edge, 0.0f)}};
                        if (auto fade = vertical(edge_stops, 3); fade.get())
                            StrokeChromeTabEdge(dc, fade.get(), tabRc, shape, edge_w);
                    }
                } else {
                    // The sheet-coloured tab is only a shade off the title bar (dark:
                    // #202020 on #1A1A1A), so a hairline traces it from shoulder to
                    // shoulder: lit on dark, a soft slate line on light.
                    if (dark_ui || glass_mode) {
                        // A faint top light that is gone by the bottom, so the tab
                        // lifts off the title bar and still meets the sheet with no seam.
                        const D2D1_GRADIENT_STOP stops[] = {{0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, glass_mode ? (dark_ui ? 0.10f : 0.24f) : 0.05f)},
                                                            {0.85f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)}};
                        if (auto light = vertical(stops, 2); light.get()) FillChromeTab(dc, light.get(), tabRc, shape);
                    }
                    if (active && vm.window_active) {
                        // A light accent wash across the top 60% (group color in a group).
                        const D2D1_GRADIENT_STOP stops[] = {{0.0f, WithAlpha(active_tint, dark_ui ? 0.14f : 0.10f)},
                                                            {0.6f, WithAlpha(active_tint, 0.0f)}};
                        if (auto wash = vertical(stops, 2); wash.get()) FillChromeTab(dc, wash.get(), tabRc, shape);
                    }
                    // The edge fades out over the lower part, so the shoulders melt
                    // into the sheet instead of ending on the address bar's row.
                    const D2D1_COLOR_F edge = glass_mode ? HexColor(0xFFFFFF) : (dark_ui ? HexColor(0xFFFFFF) : HexColor(0x303B50));
                    const float edge_a = glass_mode ? (dark_ui ? 0.34f : 0.72f) : (dark_ui ? 0.13f : 0.16f);
                    // Liquid glass has no opaque sheet below for the tab to run
                    // into, so a fading edge left its inverted bottom corners
                    // invisible (worst over dark wallpapers): there the line
                    // stays on down through both flares.
                    const float flare_a = glass_mode ? edge_a * (dark_ui ? 0.9f : 0.62f) : 0.0f;
                    const D2D1_GRADIENT_STOP edge_stops[] = {{0.0f, WithAlpha(edge, edge_a)},
                                                             {0.55f, WithAlpha(edge, glass_mode ? (std::max)(edge_a * 0.72f, flare_a) : edge_a * 0.72f)},
                                                             {0.95f, WithAlpha(edge, flare_a)}};
                    if (auto fade = vertical(edge_stops, 3); fade.get())
                        StrokeChromeTabEdge(dc, fade.get(), tabRc, shape, edge_w);
                }
            }
            if (vm.tabs[i].flash > 0.0f && part != 2) {
                MakeBrush(dc, WithAlpha(theme.accent, (dark_ui ? 0.34f : 0.26f) * vm.tabs[i].flash), brFillHover_);
                FillChromeTab(dc, brFillHover_.get(), tabRc, shape);
            }
            // Grouped tabs draw the same top strip as the ungrouped active tab,
            // just in their group color instead of the accent.
            const bool has_color = vm.tabs[i].color_rgb != 0;
            if (has_color && part != 2) {
                D2D1_COLOR_F line = HexColor(vm.tabs[i].color_rgb);
                if (!active) line.a *= 0.55f;
                MakeBrush(dc, line, brAccent_);
                FillChromeTabAccent(dc, brAccent_.get(), tabRc, shape, 2.0f * scale_);
            }
            if (active && part != 2) {
                // .tab.on::after: 18x3 DIP, 2 DIP above the bottom, under the
                // icon (centered on icon-only tabs).
                const bool icon_tab = (i < strip.icon_only.size() && strip.icon_only[i]) || (pinned && !vm.show_pinned_tab_names);
                const float bar_w = std::max(0.0f, std::min(18.0f * scale_, tabW - 12.0f * scale_));
                const float bar_x = icon_tab ? tabRc.left + (tabW - bar_w) * 0.5f
                    : tabRc.left + (6.0f + (vm.tabs[i].marker_rgb != 0 ? 12.0f : 0.0f)) * scale_;
                // On dark the accent is lifted a little so the bar reads against
                // the near-black sheet as clearly as it does on light.
                const D2D1_COLOR_F bar = (!vm.window_active && !IsHighContrast()) ? theme.text_disabled
                    : vm.tabs[i].color_rgb ? HexColor(vm.tabs[i].color_rgb)
                    : dark_ui && !IsHighContrast() ? GlassAccentInk(theme.accent, true) : theme.accent;
                MakeBrush(dc, bar, brAccent_);
                if (bar_w > 0.0f)
                    FillRoundedRect(dc, brAccent_.get(), std::round(bar_x), std::round(tabRc.bottom - 5.0f * scale_), bar_w, 3.0f * scale_, 1.5f * scale_);
            }
        }
        if (part == 1) return;
        if ((i < strip.icon_only.size() && strip.icon_only[i]) || (pinned && !vm.show_pinned_tab_names)) {
            // Chrome pinned tab: centered icon, no title, no close button
            // (the tooltip names it).
            DrawIconText(left, tabY, tabW, tabH,
                vm.tabs[i].title.empty() ? kIconFolder
                    : vm.tabs[i].title == pulse::l10n::Get(pulse::l10n::StringId::Settings)
                        ? kIconSettings : kIconFolder, L"[]",
                active ? theme.icon_folder : theme.text_secondary, 0.85f);
            return;
        }
        const float markerReserve = vm.tabs[i].marker_rgb != 0 ? 12.0f * scale_ : 0.0f;
        if (markerReserve > 0.0f) {
            MakeBrush(dc, HexColor(vm.tabs[i].marker_rgb), brAccent_);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 14.0f * scale_,
                tabY + tabH * 0.5f), 3.0f * scale_, 3.0f * scale_), brAccent_.get());
        }
        DrawIconText(left + kTabIconLeftDip * scale_ + markerReserve, tabY, 16.0f * scale_, tabH,
            vm.tabs[i].title == pulse::l10n::Get(pulse::l10n::StringId::Settings)
                ? kIconSettings : kIconFolder, L"[]",
            active ? theme.icon_folder : theme.text_secondary, 0.85f);
        // .tab / .tab.on: inactive titles step back to the secondary text in
        // both themes and come forward on hover; the active one is full text.
        const D2D1_COLOR_F kit_tab_ink = vm.dark ? HexColor(0xF3F6FB) : HexColor(0x1A2232);
        MakeBrush(dc, kit_tab ? kit_tab_ink : active || hovered ? theme.text : theme.text_secondary, brText_);
        const bool show_close = TabCloseVisible(vm, static_cast<int>(i), tabW, scale_) ||
                                strip.AtFitWidth(i);
        const float closeSz = kTabCloseSizeDip * scale_;
        const float closePad = kTabClosePadDip * scale_;
        const float closeReserve = show_close ? (closePad + closeSz + 6.0f * scale_)
                                              : 6.0f * scale_;
        const float titleLeft = left + kTabTitleLeftDip * scale_ + markerReserve;
        const float titleW = std::max(0.0f, tabW - kTabTitleLeftDip * scale_ - markerReserve - closeReserve);
        IDWriteTextFormat* tab_fmt = active ? compositor_->TabActiveFormat() : compositor_->TabFormat();
        if (glass_mode && !IsHighContrast() && tab_fmt && !vm.tabs[i].title.empty() && titleW > 1.0f) {
            const D2D1_COLOR_F ink = brText_->GetColor();
            if (ink.a >= 0.35f) {
                const auto prot = MakeGlassTextProtection(GlassPerceivedLuma(ink) > 0.55f,
                                                          painter_.GlassVeilAlpha(), true);
                if (prot.active) {
                    D2D1_COLOR_F sh = prot.color;
                    sh.a *= std::clamp(ink.a, 0.0f, 1.0f);
                    if (sh.a >= 0.015f) {
                        MakeBrush(dc, sh, brGlassTextShadow_);
                        if (brGlassTextShadow_.get()) {
                            const D2D1_RECT_F s_rc = D2D1::RectF(
                                titleLeft, tabY + prot.offset_y_dip * scale_,
                                titleLeft + titleW, tabY + tabH + prot.offset_y_dip * scale_);
                            dc->DrawText(vm.tabs[i].title.c_str(), static_cast<UINT32>(vm.tabs[i].title.size()),
                                         tab_fmt, &s_rc, brGlassTextShadow_.get(),
                                         D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
                        }
                    }
                }
            }
        }
        DrawTabTitleFaded(compositor_, tab_fmt, brText_.get(),
                          vm.tabs[i].title, titleLeft, tabY, titleW, tabH, scale_);
        if (show_close) {
            const float closeY = tabY + (tabH - closeSz) * 0.5f;
            const float closeX = left + tabW - closePad - closeSz;
            if (IsHovered(vm, HitTestResult::TabClose, static_cast<int>(i)) &&
                !glass_style_.Widget(GlassWidget::Quiet, {closeX, closeY, closeX + closeSz, closeY + closeSz}, {.hovered = true})) {
                MakeBrush(dc, theme.fill_hover, brFillPressed_);
                FillRoundedRect(dc, brFillPressed_.get(), closeX, closeY, closeSz, closeSz, r);
            }
            DrawIconText(closeX, closeY, closeSz, closeSz,
                kIconCloseSmall, L"x", kit_tab ? WithAlpha(kit_tab_ink, 0.72f) : theme.text_secondary, 0.62f);
        }
    };
    const int dragI = (strip.item_rects.empty() || vm.tab_layout == 0) ? vm.tab_drag_index : -1;
    // Group chips sit at run starts: Edge-style solid blocks, not pill badges.
    auto brighten = [&](const D2D1_COLOR_F& c) {
        // Toward white (dark theme) or black (light) for readable chip text.
        D2D1_COLOR_F out = c;
        const float t = 0.35f;
        const float target = dark_ui ? 1.0f : 0.0f;
        out.r += (target - out.r) * t;
        out.g += (target - out.g) * t;
        out.b += (target - out.b) * t;
        out.a = 1.0f;
        return out;
    };
    if (TabStripShown()) {
    // Overflowing strip: tabs are clipped between the scroll arrows and fade
    // out toward an edge that has more tabs beyond it. An opacity mask keeps
    // the fade correct over wallpapers and translucent chrome.
    bool tabLayer = false;
    if (strip.overflow && strip.view_right > strip.view_left) {
        const float view = strip.view_right - strip.view_left;
        const float fade = std::min(24.0f * scale_, view * 0.25f) / view;
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, D2D1::ColorF(0, 0, 0, strip.scroll > 0.5f ? 0.0f : 1.0f)},
            {fade, D2D1::ColorF(0, 0, 0, 1.0f)},
            {1.0f - fade, D2D1::ColorF(0, 0, 0, 1.0f)},
            {1.0f, D2D1::ColorF(0, 0, 0, strip.scroll < strip.max_scroll - 0.5f ? 0.0f : 1.0f)}};
        ComPtr<ID2D1GradientStopCollection> collection;
        ComPtr<ID2D1LinearGradientBrush> mask;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 4, &collection)) && collection.get() &&
            SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(strip.view_left, 0.0f),
                                                    D2D1::Point2F(strip.view_right, 0.0f)),
                collection.get(), &mask)) && mask.get()) {
            // The active tab's inverted bottom corners reach past the view; the
            // mask clamps to its edge stops, so they show at the scroll ends
            // (first / last tab fully in view) and stay hidden while faded.
            const float flare_pad = 20.0f * scale_;
            dc->PushLayer(D2D1::LayerParameters1(D2D1::RectF(strip.view_left - flare_pad, 0.0f, strip.view_right + flare_pad, h),
                                                 nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                 D2D1::IdentityMatrix(), 1.0f, mask.get(),
                                                 D2D1_LAYER_OPTIONS1_NONE), nullptr);
            tabLayer = true;
        }
    }
    for (const auto& chip : strip.chips) {
        if (chip.width <= 0 || chip.group < 0 || chip.group >= static_cast<int>(vm.tab_groups.size())) continue;
        const TabGroupView& gv = vm.tab_groups[static_cast<size_t>(chip.group)];
        const D2D1_COLOR_F gc = HexColor(gv.color_rgb);
        const float ch = strip.h - 8.0f * scale_;
        // Chip drag: the group's chip floats with its run (alone if collapsed).
        float chipLeft = chip.left + gv.x_offset;
        if (vm.tab_drag_chip && dragI >= 0 && dragI < static_cast<int>(vm.tabs.size()) &&
            vm.tabs[static_cast<size_t>(dragI)].group == chip.group) {
            chipLeft = gv.collapsed ? vm.tab_drag_x
                                    : vm.tab_drag_x - chip.width - 4.0f * scale_;
        }
        const D2D1_RECT_F rc = D2D1::RectF(chipLeft, chip.top + 4.0f * scale_,
                                           chipLeft + chip.width,
                                           chip.top + 4.0f * scale_ + ch);
        const bool chip_hovered = IsHovered(vm, HitTestResult::TabGroup, chip.group);
        const bool named = !gv.name.empty() && chip.width >= 32.0f*scale_;
        D2D1_COLOR_F fill = gc;
        if (glass_style_.Active() && !IsHighContrast()) {
            // Liquid glass: an unnamed group is a slim colour capsule and a
            // named one a tinted pill with a hairline rim, not a solid block.
            if (named) {
                const float pill_r = ch * 0.5f;
                fill.a = chip_hovered ? 0.34f : 0.24f;
                MakeBrush(dc, fill, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), rc.left, rc.top, chip.width, ch, pill_r);
                D2D1_COLOR_F rim = gc;
                rim.a = chip_hovered ? 0.72f : 0.54f;
                MakeBrush(dc, rim, brFillHover_);
                const float line = std::max(1.0f, scale_);
                const float rim_r = std::max(0.0f, pill_r - line * 0.5f);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(rc.left + line * 0.5f, rc.top + line * 0.5f,
                                rc.left + chip.width - line * 0.5f, rc.top + ch - line * 0.5f),
                    rim_r, rim_r), brFillHover_.get(), line);
            } else {
                const float bead_w = std::min(chip.width, (chip_hovered ? 7.0f : 5.0f) * scale_);
                const float bead_h = std::min(ch, 16.0f * scale_);
                fill.a = chip_hovered ? 1.0f : 0.92f;
                MakeBrush(dc, fill, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), rc.left + (chip.width - bead_w) * 0.5f,
                                rc.top + (ch - bead_h) * 0.5f, bead_w, bead_h, bead_w * 0.5f);
            }
        } else {
        fill.a *= named ? (chip_hovered ? 0.42f : 0.32f)
                        : (chip_hovered ? 1.0f : 0.85f);
        MakeBrush(dc, fill, brFillHover_);
        FillRoundedRect(dc, brFillHover_.get(), rc.left, rc.top, chip.width, ch,
                        5.0f * scale_);
        }
        if (named) {
            MakeBrush(dc, brighten(gc), brText_);
            DrawTextRect(dc, compositor_->SmallFormat(), brText_.get(), gv.name,
                rc.left + 8.0f * scale_, rc.top, chip.width - 16.0f * scale_, ch);
        }
    }
    int activeI = -1;
    const int dragN = std::max(1, vm.tab_drag_count);
    auto inDragRun = [&](int i) { return dragI >= 0 && i >= dragI && i < dragI + dragN; };
    // ---- Tab motion bookkeeping: which tabs appeared or went away. ----
    const uint64_t tnow = motion_now_;
    const bool tabDragging = dragI >= 0;
    const bool stripMotion = TabStripMotionSupported(!strip.item_rects.empty(), vm.tab_layout);
    bool tabMoving = false;
    {
        std::vector<uintptr_t> ids;
        ids.reserve(vm.tabs.size());
        for (const auto& t : vm.tabs)
            if (!t.hidden && t.id) ids.push_back(t.id);
        std::sort(ids.begin(), ids.end());
        if (ids != tab_ids_prev_) {
            const bool primed = !tab_ids_prev_.empty() && !tabDragging;
            tab_anim_on_ = motion::SystemAnimationsEnabled();
            if (primed && tab_anim_on_) {
                for (uintptr_t id : ids)
                    if (!std::binary_search(tab_ids_prev_.begin(), tab_ids_prev_.end(), id))
                        tab_slots_[id].born = tnow;
                for (uintptr_t id : tab_ids_prev_) {
                    if (std::binary_search(ids.begin(), ids.end(), id)) continue;
                    const auto it = tab_slots_.find(id);
                    if (it == tab_slots_.end() || it->second.seen + 1 < motion_frame_) continue;
                    if (tab_ghosts_.size() < 12)
                        tab_ghosts_.push_back({it->second.title, it->second.last, tnow});
                }
            }
            for (auto it = tab_slots_.begin(); it != tab_slots_.end();) {
                if (std::binary_search(ids.begin(), ids.end(), it->first)) ++it;
                else it = tab_slots_.erase(it);
            }
            ++tab_gen_;
            tab_ids_prev_ = std::move(ids);
        }
    }
    constexpr motion::SpringSpec kTabPlateSpring{900.0f, 56.0f};
    const uint32_t popMs = motion::SpringSettleMs(motion::spring::Pop);
    // Rest slot -> drawn left: siblings spring to their new slots when the
    // set of tabs changes; resizes and scrolling follow at once.
    std::vector<float> lefts(vm.tabs.size(), 0.0f);
    for (size_t i = 0; i < vm.tabs.size(); ++i) {
        if (vm.tabs[i].hidden || inDragRun(static_cast<int>(i))) continue;
        const float extra = i < strip.extra.size() ? strip.extra[i] : 0.0f;
        float left = strip.x0
            + (static_cast<float>(i) + vm.tabs[i].x_offset) * strip.pitch + extra;
        if (!strip.item_rects.empty()) left = strip.ItemRect(vm, i).left;
        const float w = strip.Width(vm, i);
        if (vm.tabs[i].id) {
            TabSlotMotion& m = tab_slots_[vm.tabs[i].id];
            if (!tabDragging && stripMotion) {
                m.rect.SetAnimationsEnabled(tab_anim_on_);
                const D2D1_RECT_F r = m.rect.Update(1, static_cast<int64_t>(tab_gen_),
                    D2D1::RectF(left, 0.0f, left + w, 1.0f), motion_frame_, tnow, motion::spring::Smooth);
                if (m.rect.Active(tnow)) tabMoving = true;
                left = r.left;
            }
            m.seen = motion_frame_;
            m.last = D2D1::RectF(left, tabY, left + w, tabY + tabH);
            if (m.title != vm.tabs[i].title) m.title = vm.tabs[i].title;
        }
        lefts[i] = left;
        if (vm.tabs[i].active) activeI = static_cast<int>(i);
    }
    // A new tab pops in: scale .9 -> 1, rising 6 px, fading in (spring Pop).
    auto drawSlot = [&](size_t i, int part) {
        const float left = lefts[i];
        const auto it = vm.tabs[i].id ? tab_slots_.find(vm.tabs[i].id) : tab_slots_.end();
        const uint64_t born = it != tab_slots_.end() ? it->second.born : 0;
        if (stripMotion && born && tnow - born < popMs) {
            tabMoving = true;
            const float p = motion::SpringProgress(motion::spring::Pop, static_cast<float>(tnow - born));
            const float alpha = (std::clamp)(p, 0.0f, 1.0f);
            const float sc = 0.9f + 0.1f * p;
            const float w = strip.Width(vm, i);
            const D2D1_POINT_2F c = D2D1::Point2F(left + w * 0.5f, tabY + tabH * 0.5f);
            D2D1_MATRIX_3X2_F old{};
            dc->GetTransform(&old);
            dc->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, c) *
                             D2D1::Matrix3x2F::Translation(0.0f, 6.0f * scale_ * (1.0f - p)) *
                             *D2D1::Matrix3x2F::ReinterpretBaseType(&old));
            dc->PushLayer(D2D1::LayerParameters1(D2D1::RectF(left - 16.0f * scale_, 0.0f,
                                                             left + w + 16.0f * scale_, h + 4.0f * scale_),
                                                 nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                 D2D1::IdentityMatrix(), alpha, nullptr,
                                                 D2D1_LAYER_OPTIONS1_NONE), nullptr);
            drawTab(i, left, false, part, -1.0f);
            dc->PopLayer();
            dc->SetTransform(old);
            return;
        }
        if (born) it->second.born = 0;
        drawTab(i, left, false, part, -1.0f);
    };
    // The active plate glides between slots; while it moves it is drawn
    // under the other tabs, at rest on top as before.
    bool plateGliding = false;
    D2D1_RECT_F plateRc{};
    if (stripMotion && activeI >= 0 && !tabDragging && vm.tabs[static_cast<size_t>(activeI)].id) {
        const size_t i = static_cast<size_t>(activeI);
        const float w = strip.Width(vm, i);
        tab_plate_.SetAnimationsEnabled(tab_anim_on_);
        plateRc = tab_plate_.Update(2, static_cast<int64_t>(vm.tabs[i].id),
            D2D1::RectF(lefts[i], 0.0f, lefts[i] + w, 1.0f), motion_frame_, tnow, kTabPlateSpring);
        if (integration_tab_plate_observer)
            integration_tab_plate_observer(this, motion_frame_, tnow, scale_, plateRc,
                D2D1::RectF(lefts[i], 0.0f, lefts[i] + w, 1.0f));
        plateGliding = tab_plate_.Active(tnow) &&
                       (std::fabs(plateRc.left - lefts[i]) > 0.5f || std::fabs(plateRc.right - lefts[i] - w) > 0.5f);
        if (plateGliding) {
            tabMoving = true;
            drawTab(i, plateRc.left, false, 1, plateRc.right - plateRc.left);
        }
    }
    if (!stripMotion || tabDragging || activeI < 0) tab_plate_.Hide();
    for (size_t i = 0; i < vm.tabs.size(); ++i) {
        if (vm.tabs[i].hidden) continue;
        if (inDragRun(static_cast<int>(i))) continue;
        if (static_cast<int>(i) == activeI) continue;
        drawSlot(i, 0);
    }
    if (activeI >= 0 && !inDragRun(activeI) && !vm.tabs[static_cast<size_t>(activeI)].hidden)
        drawSlot(static_cast<size_t>(activeI), plateGliding ? 2 : 0);
    // Closed tabs fade and shrink to .88 in place (120 ms, ease-in).
    if (!stripMotion) tab_ghosts_.clear();
    for (auto it = tab_ghosts_.begin(); it != tab_ghosts_.end();) {
        const float e = static_cast<float>(tnow - it->start) / 120.0f;
        if (e >= 1.0f) { it = tab_ghosts_.erase(it); continue; }
        tabMoving = true;
        const float k = e * e;
        const D2D1_RECT_F& g = it->rc;
        const float sc = 1.0f - 0.12f * k;
        D2D1_MATRIX_3X2_F old{};
        dc->GetTransform(&old);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F((g.left + g.right) * 0.5f,
                                                                       (g.top + g.bottom) * 0.5f)) *
                         *D2D1::Matrix3x2F::ReinterpretBaseType(&old));
        dc->PushLayer(D2D1::LayerParameters1(D2D1::RectF(g.left, g.top, g.right, g.bottom), nullptr,
                                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(),
                                             1.0f - k, nullptr, D2D1_LAYER_OPTIONS1_NONE), nullptr);
        const float gw = g.right - g.left;
        DrawIconText(g.left + kTabIconLeftDip * scale_, tabY, 16.0f * scale_, tabH, kIconFolder, L"[]",
                     theme.text_secondary, 0.85f);
        MakeBrush(dc, theme.text, brText_);
        DrawTabTitle(compositor_, compositor_->TabFormat(), brText_.get(),
                     it->title, g.left + kTabTitleLeftDip * scale_, tabY,
                     (std::max)(0.0f, gw - (kTabTitleLeftDip + 6.0f) * scale_), tabH, scale_);
        dc->PopLayer();
        dc->SetTransform(old);
        ++it;
    }
    // The dragged run floats as one block (browser group drag); collapsed
    // members stay hidden and do not take float width.
    if (dragI >= 0 && dragI < static_cast<int>(vm.tabs.size())) {
        // Lifted: the run grows to 1.04 with spring Pop as the drag starts.
        if (!tab_lift_start_) {
            tab_lift_start_ = tnow;
            tab_anim_on_ = motion::SystemAnimationsEnabled();
        }
        float sc = 1.0f;
        if (tab_anim_on_) {
            const float age = static_cast<float>(tnow - tab_lift_start_);
            sc = 1.0f + 0.04f * motion::SpringProgress(motion::spring::Pop, age);
            if (age < static_cast<float>(popMs)) tabMoving = true;
        }
        int runN = 0;
        for (int k = 0; k < dragN && dragI + k < static_cast<int>(vm.tabs.size()); ++k)
            if (!vm.tabs[static_cast<size_t>(dragI + k)].hidden) ++runN;
        D2D1_MATRIX_3X2_F old{};
        dc->GetTransform(&old);
        if (sc != 1.0f) {
            float runW = -control_gap_;
            for (int k = 0; k < dragN && dragI + k < static_cast<int>(vm.tabs.size()); ++k)
                if (!vm.tabs[static_cast<size_t>(dragI + k)].hidden)
                    runW += strip.Width(vm, static_cast<size_t>(dragI + k)) + control_gap_;
            dc->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F(vm.tab_drag_x + runW * 0.5f,
                                                                           tabY + tabH * 0.5f)) *
                             *D2D1::Matrix3x2F::ReinterpretBaseType(&old));
        }
        float floatX = vm.tab_drag_x;
        // Motion v2 "tabdetach": pulled off the strip, the tab follows the
        // cursor and a window body grows out beneath it, so the tear-off
        // reads as the tab becoming a window rather than a sudden jump.
        const float pull = tab_anim_on_ ? (std::clamp)(vm.tab_detach_pull, 0.0f, 1.0f) : 0.0f;
        if (pull > 0.02f && runN == 1) {
            const float e = pull * pull * (3.0f - 2.0f * pull);
            const float tw = strip.Width(vm, static_cast<size_t>(dragI));
            const float dy = vm.tab_detach_dy * 0.85f;
            const D2D1_RECT_F body = D2D1::RectF(
                vm.tab_drag_x - 4.0f * scale_ * e, tabY + tabH * 0.5f + dy,
                vm.tab_drag_x + tw + 150.0f * scale_ * e, tabY + tabH + dy + 84.0f * scale_ * e);
            const float r = 8.0f * scale_;
            D2D1_COLOR_F fill = ThemePackColorOr("surfaceFlyout", vm.dark, dark_ui ? HexColor(0x2B2B2B) : HexColor(0xFFFFFF));
            fill.a = 0.92f * e;
            MakeBrush(dc, D2D1::ColorF(0, 0, 0, (dark_ui ? 0.30f : 0.14f) * e), brFillHover_);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(body.left, body.top + 3.0f * scale_,
                                                                   body.right, body.bottom + 4.0f * scale_), r, r),
                                     brFillHover_.get());
            MakeBrush(dc, fill, brFillSelected_);
            dc->FillRoundedRectangle(D2D1::RoundedRect(body, r, r), brFillSelected_.get());
            MakeBrush(dc, WithAlpha(theme.stroke_card, theme.stroke_card.a * e), brStrokeCard_);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(body, r, r), brStrokeCard_.get(), 1.0f);
            // Placeholder rows hint at the folder the window will show.
            MakeBrush(dc, WithAlpha(theme.text_secondary, 0.16f * e), brFillHover_);
            for (int row = 0; row < 3; ++row) {
                const float rowY = tabY + tabH + dy + (14.0f + 18.0f * static_cast<float>(row)) * scale_ * e;
                if (rowY + 6.0f * scale_ > body.bottom - 6.0f * scale_) break;
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(body.left + 12.0f * scale_, rowY,
                    body.left + 12.0f * scale_ + (body.right - body.left - 24.0f * scale_) * (0.8f - 0.2f * row),
                    rowY + 6.0f * scale_), 3.0f * scale_, 3.0f * scale_), brFillHover_.get());
            }
            D2D1_MATRIX_3X2_F cur{};
            dc->GetTransform(&cur);
            dc->SetTransform(cur * D2D1::Matrix3x2F::Translation(0.0f, dy));
        }
        for (int k = 0; k < dragN && dragI + k < static_cast<int>(vm.tabs.size()); ++k) {
            if (vm.tabs[static_cast<size_t>(dragI + k)].hidden) continue;
            drawTab(static_cast<size_t>(dragI + k), floatX, true, 0, -1.0f);
            floatX += strip.Width(vm, static_cast<size_t>(dragI + k)) + 2.0f*scale_;
        }
        dc->SetTransform(old);
    } else {
        tab_lift_start_ = 0;
    }
    if (tabMoving) tab_motion_until_ = tnow + 60;

    // A tab dragged from another window lands here (multi-window M6b): a bar
    // in the gap before the visible tab at the index, or after the last tab.
    if (vm.tab_drop_index >= 0) {
        float barX = strip.x0;
        for (size_t i=0;i<vm.tabs.size();++i)
            if (!vm.tabs[i].hidden && strip.Width(vm,i)>0) barX=strip.ItemRect(vm,i).right+scale_;
        for (size_t i=static_cast<size_t>(vm.tab_drop_index);i<vm.tabs.size();++i) {
            if (vm.tabs[i].hidden || strip.Width(vm,i)<=0) continue;
            barX=strip.ItemRect(vm,i).left-scale_;
            break;
        }
        const float half = 1.5f * scale_;
        MakeBrush(dc, theme.accent, brAccent_);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barX - half, tabY + tabH * 0.18f,
                                                               barX + half, tabY + tabH * 0.82f),
                                                   half, half),
                                 brAccent_.get());
    }

    // A file drag resting on a tab (multi-window M6e): the tab lights up and
    // an underline fills while the spring timer runs; when full, it opens.
    D2D1_RECT_F fileDropTab{};
    if (vm.tab_file_drop >= 0 && TabItemRect(vm, rect.right, vm.tab_file_drop, &fileDropTab)) {
        const float inset = 3.0f * scale_;
        const float radius = 6.0f * scale_;
        MakeBrush(dc, WithAlpha(theme.accent, theme.accent.a * 0.16f), brAccent_);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(fileDropTab.left + inset, fileDropTab.top + inset,
                                                               fileDropTab.right - inset, fileDropTab.bottom - inset),
                                                   radius, radius),
                                 brAccent_.get());
        const float progress = (std::clamp)(vm.tab_file_drop_progress, 0.0f, 1.0f);
        const float lineH = 2.5f * scale_;
        const float lineL = fileDropTab.left + 3.0f * inset;
        const float lineR = lineL + (fileDropTab.right - fileDropTab.left - 6.0f * inset) * progress;
        if (lineR > lineL) {
            MakeBrush(dc, theme.accent, brAccent_);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(lineL, fileDropTab.bottom - inset - lineH,
                                                                   lineR, fileDropTab.bottom - inset),
                                                       lineH * 0.5f, lineH * 0.5f),
                                     brAccent_.get());
        }
    }

    // The tab and sheet form one surface; a straight rule here breaks the shoulders.

    if (tabLayer) dc->PopLayer();
    if (!strip.hidden_indices.empty() && vm.tab_overflow_list) {
        // 收进列表: 「⧉ N ⌄」 as the title bar's tab list (ui_toolbar.cpp).
        const D2D1_RECT_F& tl = strip.overflow_button;
        if (IsHovered(vm, HitTestResult::TabScroll, 0))
            painter_.FillRoundedRect(tl, theme.radius_control * scale_, theme.fill_hover);
        int count = 0;
        for (const auto& tab : vm.tabs) count += tab.hidden ? 0 : 1;
        const float bh = tl.bottom - tl.top;
        DrawIconText(tl.left + 8 * scale_, tl.top, 16 * scale_, bh, command_icons::kGlyphTabStrip, L"", theme.text_secondary, 0.85f);
        painter_.DrawText(std::to_wstring(count), D2D1::RectF(tl.left + 28 * scale_, tl.top, tl.right - 18 * scale_, tl.bottom),
                          compositor_->TextFormat(), theme.text);
        DrawIconText(tl.right - 18 * scale_, tl.top, 12 * scale_, bh, L"\xE70D", L"", theme.text_secondary, 0.65f);
    } else if (!strip.hidden_indices.empty()) {
        const auto button = strip.overflow_button;
        if (IsHovered(vm, HitTestResult::TabScroll, 0))
            painter_.FillRoundedRect(button, 6.0f*scale_, theme.fill_hover);
        const std::wstring label = L"+" + std::to_wstring(strip.hidden_indices.size());
        MakeBrush(dc,theme.text_secondary,brTextSecondary_);
        const float label_width=MeasureTextWidth(compositor_->DwriteFactory(),compositor_->SmallFormat(),label);
        if (label_width <= button.right-button.left-4.0f*scale_) {
            DrawTabTitleFaded(compositor_,compositor_->SmallFormat(),brTextSecondary_.get(),label,
                button.left+2.0f*scale_,button.top,button.right-button.left-4.0f*scale_,button.bottom-button.top,scale_);
        } else {
            const float cx=(button.left+button.right)*.5f, cy=(button.top+button.bottom)*.5f;
            const float arm=std::min(4.0f*scale_,(button.right-button.left)*.3f);
            dc->DrawLine({cx-arm,cy-arm*.5f},{cx,cy+arm*.5f},brTextSecondary_.get(),1.25f*scale_);
            dc->DrawLine({cx,cy+arm*.5f},{cx+arm,cy-arm*.5f},brTextSecondary_.get(),1.25f*scale_);
        }
    }
    if (strip.overflow) {
        for (const int direction : {-1, 1}) {
            const float ax = direction < 0 ? strip.view_left - strip.arrow_w : strip.view_right;
            const bool enabled = direction < 0 ? strip.scroll > 0.5f : strip.scroll < strip.max_scroll - 0.5f;
            if (!enabled) continue; // Keep the slot, but hide arrows at either endpoint.
            const bool hot = IsHovered(vm, HitTestResult::TabScroll, direction);
            DrawButton(D2D1::RectF(ax, tabY, ax + strip.arrow_w, tabY + tabH), theme,
                       hot ? theme.fill_hover : kTransparent,
                       direction < 0 ? kIconChevronLeft : kIconChevronRight, direction < 0 ? L"<" : L">",
                       theme.text_secondary,
                       true, true, 0.7f);
        }
    }
    if (!strip.item_rects.empty() && strip.total_rows > strip.rows) {
        const auto pager = MakeTabPagerLayout(right, TabRowDip() * scale_, strip.rows, scale_);
        for (const int direction : {-1, 1}) {
            const bool enabled = direction < 0 ? tab_first_row_ > 0 : tab_first_row_ < strip.total_rows - strip.rows;
            const auto button = direction < 0 ? pager.up : pager.down;
            if (enabled && IsHovered(vm, HitTestResult::TabScroll, direction))
                painter_.FillRoundedRect(button, 6.0f * scale_, theme.fill_hover);
            const float cx = (button.left + button.right) * 0.5f;
            const float cy = (button.top + button.bottom) * 0.5f;
            ComPtr<ID2D1Factory> factory;
            dc->GetFactory(&factory);
            ComPtr<ID2D1PathGeometry> triangle;
            ComPtr<ID2D1GeometrySink> sink;
            if (factory.get() && SUCCEEDED(factory->CreatePathGeometry(&triangle)) && SUCCEEDED(triangle->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx, cy + direction * 2.5f * scale_), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx - 4.0f * scale_, cy - direction * 2.5f * scale_));
                sink->AddLine(D2D1::Point2F(cx + 4.0f * scale_, cy - direction * 2.5f * scale_));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                if (SUCCEEDED(sink->Close())) {
                    MakeBrush(dc, enabled ? theme.text_secondary : WithAlpha(theme.text_secondary, 0.35f), brTextSecondary_);
                    dc->FillGeometry(triangle.get(), brTextSecondary_.get());
                }
            }
        }
        painter_.DrawText(std::to_wstring(tab_first_row_ + 1) + L"/" + std::to_wstring(strip.total_rows - strip.rows + 1),
            pager.label, compositor_->SmallFormat(), theme.text_secondary, fluent::HorizontalAlignment::Center);
    }
    x = strip.new_x;
    // New tab button follows the final rest slot (not the sliding tabs); a
    // scrolling strip pins it to the right edge.
    D2D1_RECT_F newRc = D2D1::RectF(x, strip.new_y, x + 32 * scale_, strip.new_y + tabH);
    DrawButton(newRc, theme, IsHovered(vm, HitTestResult::TabNew) ? theme.fill_hover : kTransparent,
        kIconAdd, L"+", theme.text_secondary, true, true);

    } else {
        // Vertical tabs: the title bar hosts the address row; a hairline
        // separates it from the command row.
        FillRect(dc, brStrokeDivider_.get(), 0.0f, h - 1.0f, right, 1.0f);
    }
    // Title buttons and caption buttons share one icon box (title_bar_icons.html): 18 DIP, the grid's own
    // 1.75 weight, so the caption shapes (13 of the 24 units) end up as heavy as the pill's.
    struct TitleIconScope {
        float* box;
        float saved;
        ~TitleIconScope() { *box = saved; }
    } title_icon_scope{&icon_box_dip_, icon_box_dip_};
    icon_box_dip_ = 18.0f;
    if (glass_mode && !IsHighContrast()) {
        theme = MakeGlassZoneTheme(glass_base_theme_, right_glass_m, true, GlassZoneRole::Chrome);
        dark_ui = ThemeIsDark(theme);
        ApplyZoneSurface(theme, true, right_glass_m.recommended_veil_alpha);
    }
    if (chrome.count > 0) {
    // The title buttons (界面布局 › 标题栏按钮): one quiet pill, a hairline
    // wherever the list has a divider, so they read as app actions rather
    // than more caption buttons.
    const float groupHalf=(std::min)(18.0f*scale_,h*0.5f-4.0f*scale_);
    const float groupTop = h * 0.5f - groupHalf;
    const float groupBottom = h * 0.5f + groupHalf;
    if (glass_style_.Active() && !glass_mode) {
        glass_style_.Draw(GlassPart::Navigation, {chrome.group_left, groupTop, chrome.group_right, groupBottom});
    } else if (!IsHighContrast()) {
        const D2D1_COLOR_F pill_fill = glass_mode
            ? theme.fill_input
            : WithAlpha(theme.text, dark_ui ? 0.06f : 0.045f);
        MakeBrush(dc, pill_fill, brFillHover_);
        FillRoundedRect(dc, brFillHover_.get(), chrome.group_left, groupTop,
                        chrome.group_right - chrome.group_left, groupBottom - groupTop,
                        (std::min)((theme.radius_control + 2.0f) * scale_, groupHalf));  // mockup tb-group
        if (glass_mode) {
            const float group_r = (std::min)((theme.radius_control + 2.0f) * scale_, groupHalf);
            const D2D1_RECT_F pill_rc = D2D1::RectF(chrome.group_left, groupTop, chrome.group_right, groupBottom);
            painter_.StrokeRoundedRect(pill_rc, group_r, theme.stroke_card, 1.0f);
            DrawGlassCapsuleSpecularRim(dc, pill_rc, group_r, scale_, dark_ui, false, &glass_brushes_);
        }
    }
    MakeBrush(dc, IsHighContrast() ? theme.stroke_divider : WithAlpha(theme.text, 0.12f), brStrokeDivider_);
    for (int i = 0; i < chrome.divider_count; ++i)
        FillRect(dc, brStrokeDivider_.get(), chrome.dividers[static_cast<size_t>(i)], h * 0.5f - 8.0f * scale_,
                 1.0f * scale_, 16.0f * scale_);
    MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
    const float buttonTop = groupTop + 2.0f * scale_;
    const float buttonBottom = groupBottom - 2.0f * scale_;
    for (int slot_index = 0; slot_index < chrome.count; ++slot_index) {
        const TitleChrome::Slot& slot = chrome.slots[static_cast<size_t>(slot_index)];
        const D2D1_RECT_F rc = D2D1::RectF(slot.left, buttonTop, slot.left + chrome.button_w, buttonBottom);
        const float center = (rc.left + rc.right) * 0.5f;
        switch (slot.kind) {
        case kTitleButtonWin:
            // 窗口: two windows with title bars (mockup winswitch), not the
            // restore caption's outline that sits a few buttons to the right.
            DrawButton(rc, theme, IsHovered(vm, HitTestResult::WindowManageButton) ? theme.fill_hover : kTransparent,
                command_icons::kGlyphWinSwitch, L"W", theme.text, true, true);
            break;
        case kTitleButtonSettings: {
            // Open settings has no tab: the button shows as selected instead, with the
            // active tab's accent underline.
            const bool settingsSelected = vm.settings_open;
            const D2D1_COLOR_F settingsFill = settingsSelected
                ? WithAlpha(theme.accent, IsHovered(vm, HitTestResult::SettingsButton) ? 0.26f : 0.18f)
                : IsHovered(vm, HitTestResult::SettingsButton) ? theme.fill_hover : kTransparent;
            DrawButton(rc, theme, settingsFill, command_icons::kGlyphTitleSettings, L"S",
                settingsSelected && !IsHighContrast() ? theme.accent : theme.text, true, true);
            if (settingsSelected) {
                MakeBrush(dc, theme.accent, brAccent_);
                const float barW = 14.0f * scale_;
                FillRoundedRect(dc, brAccent_.get(), center - barW * 0.5f, rc.bottom - 3.0f * scale_,
                                barW, 2.5f * scale_, 1.25f * scale_);
            }
            break;
        }
        case kTitleButtonTheme: {
            // A palette (pulse_refined.html); both glyph ids draw it, so the dark one needs no special case.
            DrawButton(rc, theme, IsHovered(vm, HitTestResult::ThemeToggle) ? theme.fill_hover : kTransparent,
                vm.dark ? command_icons::kGlyphTitleThemeDark : command_icons::kGlyphTitleTheme, L"T", theme.text,
                true, true);
            break;
        }
        case kTitleButtonLayout:
            DrawButton(rc, theme, IsHovered(vm, HitTestResult::TitleLayoutButton) ? theme.fill_hover : kTransparent,
                command_icons::kGlyphUiLayout, L"L", theme.text, true, true);  // not the icon view's grid
            break;
        case kTitleButtonTray: {
            // 暂存区 with its count badge (mockup .pill .badge), selected while the shelf shows.
            const bool open = ui_chrome_.tray_open;
            const bool hot = IsHovered(vm, HitTestResult::TitleTrayButton);
            DrawButton(rc, theme, open ? WithAlpha(theme.accent, hot ? 0.26f : 0.18f) : hot ? theme.fill_hover : kTransparent,
                L"\xE8A1", L"[]", open && !IsHighContrast() ? theme.accent : theme.text, true, true);  // 暂存区 (Tray), as the sidebar
            if (ui_chrome_.tray_badge > 0 && compositor_ && compositor_->SmallFormat()) {
                const std::wstring n = ui_chrome_.tray_badge > 99 ? L"99+" : std::to_wstring(ui_chrome_.tray_badge);
                const float tw = MeasureTextWidth(compositor_->DwriteFactory(), compositor_->SmallFormat(), n);
                const float bh = 15.0f * scale_;
                const float bw = (std::max)(bh, tw + 8.0f * scale_);
                const float bl = (std::min)(rc.right - bw * 0.5f - 2.0f * scale_, rc.right) - bw * 0.5f;
                const D2D1_RECT_F badge = D2D1::RectF(bl, rc.top, bl + bw, rc.top + bh);
                painter_.FillRoundedRect(badge, bh * 0.5f, IsHighContrast() ? theme.text : theme.accent);
                const D2D1_COLOR_F ink = IsHighContrast() ? theme.bg : AutoAccentText(theme.accent);
                painter_.DrawText(n, D2D1::RectF(bl + (bw - tw) * 0.5f, badge.top, badge.right, badge.bottom),
                                  compositor_->SmallFormat(), ink);
            }
            break;
        }
        case kTitleButtonAi: {
            const bool open = vm.status.ai_open;
            const bool hot = IsHovered(vm, HitTestResult::TitleAiButton);
            DrawButton(rc, theme, open ? WithAlpha(theme.accent, hot ? 0.26f : 0.18f) : hot ? theme.fill_hover : kTransparent,
                L"\xE99A", L"AI", open && !IsHighContrast() ? theme.accent : theme.text, true, true);
            break;
        }
        default:
            break;
        }
    }
    }
    if ((glass_style_.Active() || glass_mode) && !IsHighContrast()) {
        // 液态玻璃标题栏：最小化/最大化/关闭收进一枚与左侧标题按钮组同高的玻璃胶囊，
        // 每个按钮是一枚圆形镜片：静止时只有图形，悬停浮起镜片，关闭悬停为红色着色玻璃 + 白色图形。
        // 命中区域不变（仍是右上角三个 46 DIP 宽的整格，含贴边与 Snap 布局），只换画法。
        const float half = (std::min)(18.0f * scale_, h * 0.5f - 4.0f * scale_);
        const float top = y + h * 0.5f - half, bottom = y + h * 0.5f + half;
        const float pad = 2.0f * scale_;
        // 每格就是命中格（ctrlW），镜片居中其中：指针在哪个图形上，镜片就在哪个图形上。
        const float cell = ctrlW;
        // 胶囊正好包住三颗珠（珠离右边 6 DIP，见 bead_shift；珠半径 12 DIP），两头各留 4 DIP。
        const float cap_right = right - 6.0f * scale_ - ctrlW * 0.5f + 16.0f * scale_;
        const float cap_left = right - 6.0f * scale_ - ctrlW * 2.5f - 16.0f * scale_;
        const D2D1_RECT_F capsule = D2D1::RectF(cap_left, top, cap_right, bottom);
        if (glass_style_.Active() && !glass_mode) {
            glass_style_.Draw(GlassPart::Navigation, capsule);
        } else {
            // 旧玻璃模式：与标题按钮组同样的胶囊底 + 高光边。
            const float r = half;
            MakeBrush(dc, theme.fill_input, brFillHover_);
            FillRoundedRect(dc, brFillHover_.get(), capsule.left, capsule.top, capsule.right - capsule.left,
                            capsule.bottom - capsule.top, r);
            painter_.StrokeRoundedRect(capsule, r, theme.stroke_card, 1.0f);
            DrawGlassCapsuleSpecularRim(dc, capsule, r, scale_, dark_ui, false, &glass_brushes_);
        }
        // 液态悬停：一枚镜片在三个按钮间滑动并拉伸（GlidePlate），从无到有时由小鼓起，
        // 离开时缩回消失，按下时略微压扁；滑近关闭时逐渐染成红色玻璃，叉号随之变白。
        // 圆珠整体离窗口右边缘留出空隙；点击区仍然贴到角落（最大化时甩到右上角照样能关）。
        const float bead_shift = 6.0f * scale_;
        D2D1_RECT_F lenses[3];
        for (int i = 0; i < 3; ++i) {
            const float cx = right - ctrlW * (2.5f - static_cast<float>(i)) - bead_shift;
            const float rr = (bottom - top) * 0.5f - 2.0f * pad;
            const float cyy = (top + bottom) * 0.5f;
            lenses[i] = D2D1::RectF(cx - rr, cyy - rr, cx + rr, cyy + rr);
        }
        const HitTestResult::Region cap_hits[3] = {HitTestResult::Minimize, HitTestResult::Maximize, HitTestResult::Close};
        int hot_i = -1;
        for (int i = 0; i < 3; ++i)
            if (IsHovered(vm, cap_hits[i])) hot_i = i;
#if defined(PULSE_WITH_TEST_HOOKS) || defined(PULSE_WITH_SELFTEST)
        // 截图用：PULSE_TEST_CAPTION_HOT=0/1/2 让最小化/最大化/关闭显示悬停态。
        static const int forced_hot = [] {
            wchar_t v[8]{};
            return GetEnvironmentVariableW(L"PULSE_TEST_CAPTION_HOT", v, 8) ? _wtoi(v) : -1;
        }();
        if (forced_hot >= 0 && forced_hot < 3) hot_i = forced_hot;
#endif
        static std::unordered_map<const void*, GlidePlate> caption_plates;
        GlidePlate& plate = caption_plates[this];
        const bool cap_pressed = hot_i >= 0 && vm.button_pressed;
        if (plate.Step(hot_i, hot_i >= 0 ? &lenses[hot_i] : nullptr, (lenses[0].bottom - lenses[0].top) * 0.5f,
                       motion_frame_, motion_now_, motion::SystemAnimationsEnabled() && !IsHighContrast(), cap_pressed))
            RequestMotionFrame();
        // 画廊的窗口珠：三颗圆形玻璃珠常驻；看不见的悬停镜片滑到哪颗，哪颗就鼓起，
        // 邻居跟着微微鼓起；滑近关闭时关闭珠染成红色玻璃，叉号变白。
        float redness = 0.0f;
        // The beads are lenses of the app theme (white in light, smoke in dark),
        // not of the backdrop zone; their glyphs take the bead's ink, or a white
        // glyph on a white bead over a dark wallpaper disappears.
        bool kit_beads = false;
        const float plate_cx = (plate.rect.left + plate.rect.right) * 0.5f;
        for (int i = 0; i < 3; ++i) {
            const D2D1_RECT_F& lens = lenses[i];
            const float bx = (lens.left + lens.right) * 0.5f, by = (lens.top + lens.bottom) * 0.5f;
            const float prox = plate.alpha > 0.0f
                ? std::clamp(1.0f - std::fabs(plate_cx - bx) / cell, 0.0f, 1.0f) * plate.alpha : 0.0f;
            // 悬停的那颗自己的弹簧（长大时宽高错相晃一下、按下压扁 + GLOW、边缘光跟指针）交给
            // 玻璃控件；滑动镜片只让邻居微微鼓起。
            const float br = 12.0f * scale_ * (1.0f + 0.07f * (hot_i == i ? 0.0f : prox));
            const D2D1_RECT_F bead = D2D1::RectF(bx - br, by - br, bx + br, by + br);
            fluent::ControlState st;
            st.hovered = hot_i == i;
            st.pressed = cap_pressed && hot_i == i;
            const float red = i == 2 ? prox : 0.0f;
            if (i == 2) redness = red;
            const D2D1_COLOR_F tint = i == 2 ? CaptionCloseFill(theme.danger, theme.danger_hover, st.pressed)
                                             : D2D1_COLOR_F{};
            if (!glass_style_.Widget(GlassWidget::Button, bead, st, tint, 0.0f, 0, L"caption")) {
                D2D1_COLOR_F flat = tint;
                flat.a *= red;
                painter_.FillRoundedRect(bead, br, red > 0.02f ? flat : theme.fill_hover);
            } else {
                kit_beads = true;
            }
        }
        const wchar_t* cap_glyphs[3] = {command_icons::kGlyphCapMinimize,
            vm.maximized ? command_icons::kGlyphCapRestore : command_icons::kGlyphCapMaximize,
            command_icons::kGlyphCapClose};
        const wchar_t* cap_fallbacks[3] = {L"_", vm.maximized ? L"[]" : L"\u25A1", L"x"};
        for (int i = 0; i < 3; ++i) {
            const float l = right - ctrlW * (3.0f - static_cast<float>(i)) - bead_shift;
            D2D1_COLOR_F ink = !kit_beads || IsHighContrast() ? theme.text
                : vm.dark ? HexColor(0xF3F6FB) : HexColor(0x1A2232);
            if (i == 2) {
                const float k = std::clamp(redness * 1.4f, 0.0f, 1.0f);
                ink = D2D1::ColorF(ink.r + (1.0f - ink.r) * k, ink.g + (1.0f - ink.g) * k,
                                   ink.b + (1.0f - ink.b) * k, ink.a + (1.0f - ink.a) * k);
            }
            DrawIconText(l, top, cell, bottom - top, cap_glyphs[i], cap_fallbacks[i], ink);
        }
        return;
    }
    // Window controls, right-aligned in Win11 order: min, max/restore, close.
    const float ctrlY = y;
    const float ctrlH = h;
    float cx = right;
    cx -= ctrlW;
    D2D1_RECT_F closeRc = D2D1::RectF(cx, ctrlY, cx + ctrlW, ctrlY + ctrlH);
    if (IsHovered(vm, HitTestResult::Close)) {
        MakeBrush(dc, CaptionCloseFill(theme.danger, theme.danger_hover, vm.button_pressed), brDanger_);
        FillRect(dc, brDanger_.get(), closeRc.left, closeRc.top, ctrlW, ctrlH);
    }
    DrawIconText(closeRc.left, closeRc.top, ctrlW, ctrlH, command_icons::kGlyphCapClose, L"x",
        IsHovered(vm, HitTestResult::Close) ? HexColor(0xFFFFFF) : theme.text);
    cx -= ctrlW;
    D2D1_RECT_F maxRc = D2D1::RectF(cx, ctrlY, cx + ctrlW, ctrlY + ctrlH);
    if (IsHovered(vm, HitTestResult::Maximize)) {
        MakeBrush(dc, theme.fill_hover, brFillHover_);
        FillRect(dc, brFillHover_.get(), maxRc.left, maxRc.top, ctrlW, ctrlH);
    }
    DrawIconText(maxRc.left, maxRc.top, ctrlW, ctrlH,
        vm.maximized ? command_icons::kGlyphCapRestore : command_icons::kGlyphCapMaximize,
        vm.maximized ? L"[]" : L"\u25A1", theme.text);
    cx -= ctrlW;
    D2D1_RECT_F minRc = D2D1::RectF(cx, ctrlY, cx + ctrlW, ctrlY + ctrlH);
    if (IsHovered(vm, HitTestResult::Minimize)) {
        MakeBrush(dc, theme.fill_hover, brFillHover_);
        FillRect(dc, brFillHover_.get(), minRc.left, minRc.top, ctrlW, ctrlH);
    }
    DrawIconText(minRc.left, minRc.top, ctrlW, ctrlH, command_icons::kGlyphCapMinimize, L"_", theme.text);
}

void MainRenderer::DrawTeachBubble(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                   const Theme& base_theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    if (!dc) return;
    const TeachBubbleLayout t = TeachBubbleIn(rect, ContentRect(rect.right, rect.bottom), status_height_, scale_);
    if (t.card.right - t.card.left < 200.0f * scale_) return;
    const bool liquid = glass_style_.Active() && !IsHighContrast();
    const float r = (liquid ? 20.0f : 8.0f) * scale_;   // 液态玻璃：大圆角气泡（TeachingTip 面板 20）
    auto theme = base_theme;
    // LiquidGlassUI TeachingTip：气泡下沿凝着一颗强调色玻璃珠，和面板之间一道液体细颈（指向状态栏）。
    const float tip_x = (t.card.right - t.card.left) * 0.5f / scale_;
    const bool tip_neck = liquid && glass_style_.Widget(GlassWidget::Track, t.card, {}, theme.accent, tip_x, 0, L"tip");
    if (!DrawInFrameFlyout(t.card, r, theme)) {
        MakeBrush(dc, theme.surface_flyout, brFillHover_);
        FillRoundedRect(dc, brFillHover_.get(), t.card.left, t.card.top,
                        t.card.right - t.card.left, t.card.bottom - t.card.top, r);
    }
    if (tip_neck) glass_style_.Widget(GlassWidget::Track, t.card, {}, theme.accent, tip_x, 1, L"tip");
    if (!liquid) {   // 玻璃气泡自带亮边，不再加强调色描边
        MakeBrush(dc, WithAlpha(theme.accent, 0.55f), brStrokeCard_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(t.card, r, r), brStrokeCard_.get(), 1.0f * scale_);
    }
    const D2D1_COLOR_F saved_bg = text_background_;
    text_background_ = BlendOver(theme.surface_flyout, theme.bg);
    DrawIconText(t.icon.left, t.icon.top, t.icon.right - t.icon.left, t.icon.bottom - t.icon.top,
                 L"\xE82F", L"!", theme.accent, 0.72f);
    painter_.DrawText(vm.teach.title, t.title, compositor_->HeaderFormat(), theme.text,
                      fluent::HorizontalAlignment::Left);
    ComPtr<IDWriteTextLayout> body;
    if (!vm.teach.body.empty() && SUCCEEDED(compositor_->DwriteFactory()->CreateTextLayout(
            vm.teach.body.c_str(), static_cast<UINT32>(vm.teach.body.size()), compositor_->SmallFormat(),
            t.body.right - t.body.left, t.body.bottom - t.body.top, &body))) {
        body->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        body->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        body->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        compositor_->DrawTextLayout({t.body.left, t.body.top}, body.get(), brTextSecondary_.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    fluent::ControlState closeState;
    closeState.hovered = IsHovered(vm, HitTestResult::TeachDismiss);
    painter_.DrawButton({ t.close, {}, kIconCloseSmall, fluent::ButtonKind::Transparent, closeState, true });
    fluent::ButtonSpec never;
    never.bounds = t.never;
    never.text = vm.teach.never;
    never.kind = fluent::ButtonKind::Transparent;
    never.state.hovered = IsHovered(vm, HitTestResult::TeachNever);
    painter_.DrawButton(never);
    fluent::ButtonSpec primary;
    primary.bounds = t.primary;
    primary.text = vm.teach.primary;
    primary.kind = fluent::ButtonKind::Primary;
    primary.state.hovered = IsHovered(vm, HitTestResult::TeachPrimary);
    painter_.DrawButton(primary);
    text_background_ = saved_bg;
}

void MainRenderer::DrawStatusBar(const WindowViewModel& vm, const D2D1_RECT_F& full, const Theme& in_theme) {
    task_pill_rect_ = {};
    for (auto& action : task_action_rects_) action = {};
    ID2D1DeviceContext* dc = compositor_->Dc();
    IDWriteFactory2* factory = compositor_->DwriteFactory();
    IDWriteTextFormat* small_fmt = compositor_->SmallFormat();
    const StatusBarMetrics sb = MakeStatusBarMetrics(
        vm, full, scale_, status_height_, factory, small_fmt);
    if (glass_style_.Active() && sb.bar.bottom > sb.bar.top + 4.0f * scale_) {
        const float inset = (floating_chrome_ ? 4.0f : 1.0f) * scale_;
        const float vertical = (floating_chrome_ ? 5.0f : 1.0f) * scale_;
        glass_style_.Draw(GlassPart::Status, {sb.bar.left + inset, sb.bar.top + vertical,
                                               sb.bar.right - inset, sb.bar.bottom - vertical});
    }
    const bool bar_glass = painter_.GlassMode();
    Theme theme = in_theme;
    bool bar_dark = ThemeIsDark(theme);
    GlassBackdropZoneMetrics right_sb_m{};
    const float saved_sb_veil = painter_.GlassVeilAlpha();
    if (bar_glass && !IsHighContrast()) {
        const float mid_x = (sb.bar.left + sb.bar.right) * 0.5f;
        float left_end = sb.bar.left;
        for (const D2D1_RECT_F& r : {sb.ai_chip, sb.status_label, sb.git_chip, sb.undo_chip, sb.selection_label}) {
            if (r.right > r.left) left_end = (std::max)(left_end, r.right);
        }
        if (left_end <= sb.bar.left + 60.0f * scale_) {
            left_end = (std::min)(mid_x, sb.bar.left + 320.0f * scale_);
        }
        left_end = std::clamp(left_end, sb.bar.left + 60.0f * scale_, sb.bar.right);
        const auto left_m = glass_luma_grid_.SampleZonePx(
            D2D1::RectF(sb.bar.left, sb.bar.top, left_end, sb.bar.bottom),
            frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 13);

        // Sample the exact right-aligned hint / performance text bounding box
        // instead of a coarse 50%..100% half so 70% light + 30% dark split
        // desktops never wash out the dark right 30% hint text with black ink.
        const bool sb_centered = vm.status.query_active || vm.status.task_is_update;
        const float content_r = sb.content_right;
        const float right_res = sb.right_reserved;
        D2D1_RECT_F hint_sample = D2D1::RectF(
            (std::max)(sb.bar.left, content_r - (std::max)(right_res, 200.0f * scale_)),
            sb.bar.top, content_r, sb.bar.bottom);
        if (!sb_centered && !vm.status.performance_text.empty()) {
            const std::wstring& perf_str = content_r < 1100.0f * scale_
                ? vm.status.performance_compact_text : vm.status.performance_text;
            const float perf_w = (std::min)((std::max)(0.0f, right_res - sb.pad),
                MeasureTextWidth(factory, small_fmt, perf_str) + 16.0f * scale_);
            const float hr = content_r - right_res + perf_w;
            const float hl = (std::max)(sb.bar.left, hr - (std::max)(perf_w, 80.0f * scale_));
            hint_sample = D2D1::RectF(hl, sb.bar.top, (std::max)(hl + 1.0f, hr), sb.bar.bottom);
        } else if (!sb_centered && !vm.status.hint_text.empty()) {
            const float cancel_w = vm.status.query_cancellable
                ? sb.cancel_search.right - sb.cancel_search.left + 8.0f * scale_ : 0.0f;
            const float action_w = sb.hint_action.right > sb.hint_action.left
                ? sb.hint_action.right - sb.hint_action.left + 8.0f * scale_ : 0.0f;
            const float hint_w = (std::max)(0.0f, right_res - sb.pad - cancel_w - action_w);
            const float text_w = (std::min)(hint_w,
                MeasureTextWidth(factory, small_fmt, vm.status.hint_text) + 16.0f * scale_);
            const float hr = content_r - right_res + hint_w;
            const float hl = (std::max)(sb.bar.left, hr - (std::max)(text_w, 80.0f * scale_));
            hint_sample = D2D1::RectF(hl, sb.bar.top, (std::max)(hl + 1.0f, hr), sb.bar.bottom);
        }
        right_sb_m = glass_luma_grid_.SampleZonePx(
            hint_sample, frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 14);
        theme = MakeGlassZoneTheme(glass_base_theme_, left_m, true, GlassZoneRole::Chrome);
        bar_dark = ThemeIsDark(theme);
        ApplyZoneSurface(theme, true, left_m.recommended_veil_alpha);

        // Ultra-airy whisper footer glaze coupled to each group's solved veil,
        // transitioning smoothly right at the real seam before the right-side group.
        const auto glaze_color = [](const GlassBackdropZoneMetrics& m) noexcept {
            const float a = std::clamp(m.recommended_veil_alpha * 0.52f, 0.06f, 0.28f);
            return m.light_ink ? D2D1::ColorF(0.055f, 0.070f, 0.100f, a)
                               : D2D1::ColorF(0.965f, 0.975f, 0.992f, a);
        };
        const D2D1_COLOR_F left_glaze = glaze_color(left_m);
        const D2D1_COLOR_F right_glaze = glaze_color(right_sb_m);
        if (left_m.light_ink != right_sb_m.light_ink && sb.bar.right > sb.bar.left + 4.0f) {
            const float bar_w = sb.bar.right - sb.bar.left;
            const float t_hint = std::clamp((hint_sample.left - sb.bar.left) / bar_w, 0.16f, 0.88f);
            const float t0 = (std::max)(0.04f, t_hint - 0.08f);
            const float t1 = (std::min)(0.96f, t_hint + 0.02f);
            const D2D1_GRADIENT_STOP stops[4] = {
                {0.00f, left_glaze},
                {t0, left_glaze},
                {t1, right_glaze},
                {1.00f, right_glaze},
            };
            ComPtr<ID2D1GradientStopCollection> sc;
            ComPtr<ID2D1LinearGradientBrush> grad;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 4, &sc)) && sc.get() &&
                SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(sb.bar.left, sb.bar.top),
                        D2D1::Point2F(sb.bar.right, sb.bar.top)),
                    sc.get(), &grad)) && grad.get()) {
                dc->FillRectangle(sb.bar, grad.get());
            } else {
                MakeBrush(dc, left_glaze, brBg_);
                dc->FillRectangle(sb.bar, brBg_.get());
            }
        } else {
            MakeBrush(dc, left_glaze, brBg_);
            dc->FillRectangle(sb.bar, brBg_.get());
        }
        MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
        FillRect(dc, brStrokeDivider_.get(), sb.bar.left, sb.bar.top,
                 sb.bar.right - sb.bar.left, 1.0f);
    }
    struct StatusGlassRestore {
        MainRenderer* self;
        const Theme* base;
        float veil;
        bool active;
        ~StatusGlassRestore() {
            if (active) self->ApplyZoneSurface(*base, true, veil);
        }
    } status_glass_restore{this, &in_theme, saved_sb_veil, bar_glass && !IsHighContrast()};
    if (sb.undo_chip.right > sb.undo_chip.left) {
    const uint64_t identity = vm.status.history.empty() ? 0 : vm.status.history.front().task_id * 2 + static_cast<uint64_t>(vm.status.can_redo);
    if (identity != undo_chip_identity_) { undo_chip_identity_ = identity; undo_chip_bump_at_ = motion_now_; }
    D2D1_MATRIX_3X2_F before_chip; dc->GetTransform(&before_chip);
    if (undo_chip_bump_at_ && motion_now_ - undo_chip_bump_at_ < 450 && motion::SystemAnimationsEnabled()) {
        const float progress = static_cast<float>(motion_now_ - undo_chip_bump_at_) / 450.0f;
        const float bump = 1.0f + 0.06f * (progress < 0.4f ? progress / 0.4f : (1.0f - progress) / 0.6f);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(bump, bump, D2D1::Point2F((sb.undo_chip.left+sb.undo_chip.right)*0.5f,(sb.undo_chip.top+sb.undo_chip.bottom)*0.5f)) * before_chip);
        RequestMotionFrame();
    }
    const bool history_hot = IsHovered(vm, HitTestResult::StatusUndoHistory);
    const MockupInk chip_ink = MakeMockupInk(theme, bar_dark);
    // drag_undo_mockup .undo > button:hover: the pressed wash fills the whole
    // segment, cut by the capsule's rounded ends and square at the dividers.
    const auto segment_hover = [&](D2D1_RECT_F segment) {
        MakeBrush(dc, theme.fill_pressed, brFillSelected_);
        dc->PushAxisAlignedClip(segment, D2D1_ANTIALIAS_MODE_ALIASED);
        dc->FillRoundedRectangle(D2D1::RoundedRect(sb.undo_chip, 11 * scale_, 11 * scale_), brFillSelected_.get());
        dc->PopAxisAlignedClip();
    };
    MakeBrush(dc, theme.fill_hover, brFillHover_);
    MakeBrush(dc, theme.text, brText_);
    MakeBrush(dc, theme.text_secondary, brTextSecondary_);
    MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
    const bool kit_chip = glass_style_.Draw(GlassPart::Command, sb.undo_chip, history_hot || vm.status.history_open);
    if (!kit_chip)
        dc->FillRoundedRectangle(D2D1::RoundedRect(sb.undo_chip, 11 * scale_, 11 * scale_), brFillHover_.get());
    // The glass chip is a lens of the app theme (white / smoke), not of the
    // wallpaper zone under the bar: its label and glyphs take the chip's ink.
    D2D1_COLOR_F chip_text = theme.text, chip_dim = theme.text_disabled, chip_glyph = chip_ink.accent_fg;
    if (kit_chip && !IsHighContrast()) {
        chip_text = vm.dark ? HexColor(0xF3F6FB) : HexColor(0x1A2232);
        chip_glyph = chip_text;
        chip_dim = vm.dark ? HexColor(0xF3F6FB, 0.50f) : HexColor(0x1A2232, 0.50f);
        MakeBrush(dc, chip_text, brText_);
    }
    if (vm.status.history_open) {
        MakeBrush(dc, chip_ink.accent_fg, brAccent_);
        auto outline = sb.undo_chip; outline.left += 0.5f * scale_; outline.top += 0.5f * scale_;
        outline.right -= 0.5f * scale_; outline.bottom -= 0.5f * scale_;
        dc->DrawRoundedRectangle(D2D1::RoundedRect(outline, 10.5f * scale_, 10.5f * scale_), brAccent_.get(), scale_);
    }
    if (!paneHeaderStroke_.get()) command_icons::CreateStrokeStyle(dc, &paneHeaderStroke_);
    const auto icon = [&](const D2D1_RECT_F& button, command_icons::Icon glyph, bool enabled, bool mirror) {
        if (enabled && glyph == command_icons::Icon::Undo && IsHovered(vm, mirror ? HitTestResult::StatusRedo : HitTestResult::StatusUndo))
            segment_hover(button);
        D2D1_MATRIX_3X2_F saved; dc->GetTransform(&saved);
        if (mirror) dc->SetTransform(D2D1::Matrix3x2F::Scale(-1, 1, D2D1::Point2F((button.left+button.right)*0.5f, 0)) * saved);
        MakeBrush(dc, glyph == command_icons::Icon::ChevronUp || !enabled ? chip_dim : chip_glyph, brAccent_);
        command_icons::Draw(dc, brAccent_.get(), paneHeaderStroke_.get(), glyph,
            command_icons::CenteredBounds(button, (glyph == command_icons::Icon::ChevronUp ? 8.0f : 11.0f) * scale_), 1.0f, command_icons::kStroke);
        dc->SetTransform(saved);
    };
    icon(sb.undo_button, command_icons::Icon::Undo, vm.status.can_undo, false);
    const float label_right = vm.status.can_redo ? sb.redo_button.left : sb.undo_chip.right;
    if (history_hot) segment_hover(D2D1::RectF(sb.undo_button.right, sb.undo_chip.top, label_right, sb.undo_chip.bottom));
    const auto chevron = D2D1::RectF(label_right-22*scale_, sb.undo_chip.top, label_right-2*scale_, sb.undo_chip.bottom);
    DrawGlassTextEndEllipsis(small_fmt, brText_.get(), vm.status.undo_label,
        sb.undo_button.right + 7 * scale_, sb.undo_chip.top,
        std::max(0.0f, chevron.left - sb.undo_button.right - 9 * scale_), sb.undo_chip.bottom - sb.undo_chip.top);
    icon(chevron, command_icons::Icon::ChevronUp, true, false);
    const auto divider = [&](float x) { dc->DrawLine(D2D1::Point2F(x,sb.undo_chip.top+5*scale_),D2D1::Point2F(x,sb.undo_chip.bottom-5*scale_),brStrokeDivider_.get()); };
    divider(sb.undo_button.right);
    if (vm.status.can_redo) { divider(sb.redo_button.left); icon(sb.redo_button, command_icons::Icon::Undo, true, true); }
    dc->SetTransform(before_chip);
    MakeBrush(dc, theme.accent, brAccent_);
    MakeBrush(dc, theme.fill_selected, brFillSelected_);
    }
    // Everything but the AI chip ends left of it (MakeStatusBarMetrics).
    D2D1_RECT_F rect = full;
    rect.right = sb.content_right;
    if (sb.ai_chip.right > sb.ai_chip.left) {
        // The AI chip (ai_panel_view.h): "✦ AI", what the assistant or an
        // outside client is doing, and whether Pulse 助手 is open.
        AiStatusChipView chip;
        chip.label = vm.status.ai_label;
        chip.text = vm.status.ai_text;
        chip.words = sb.ai_chip_text;
        switch (vm.status.ai_state) {
        case StatusAiState::Busy: chip.state = AiChipState::Busy; break;
        case StatusAiState::Waiting: chip.state = AiChipState::Waiting; break;
        case StatusAiState::Done: chip.state = AiChipState::Done; break;
        case StatusAiState::Error: chip.state = AiChipState::Error; break;
        case StatusAiState::Warn: chip.state = AiChipState::Warn; break;
        default: chip.state = AiChipState::Idle; break;
        }
        chip.progress = vm.status.ai_progress;
        chip.open = vm.status.ai_open;
        chip.unread = vm.status.ai_unread;
        chip.hover = IsHovered(vm, HitTestResult::StatusBarAi);
        chip.pressed = chip.hover && vm.status.ai_pressed;
        chip.dark = bar_dark;
        ai_panel_.DrawStatusChip(compositor_, theme, chip, sb.ai_chip, scale_, motion_now_);
        // Pulse 助手 closed and done: the bubble over the chip (.peek).
        ai_panel_.DrawPeek(compositor_, vm.ai_panel, theme, sb.ai_chip, scale_, motion_now_,
            [&](const D2D1_RECT_F& r, float radius, Theme& ink, float opacity) {
                return DrawInFrameFlyout(r, radius, ink, opacity);
            });
    }
    const bool centered_progress = vm.status.query_active || vm.status.task_is_update;
    float y = sb.bar.top;
    // Sits on the shared sheet painted by Render(); no own fill or top rule.
    if (sb.pane_who_label.right > sb.pane_who_label.left) {
        const D2D1_COLOR_F who_ink = bar_glass
            ? GlassAccentInk(theme.accent, bar_dark)
            : ((!IsHighContrast() && bar_dark)
                ? MixColor(theme.accent, HexColor(0xFFFFFF), 0.28f) : theme.accent);
        MakeBrush(dc, who_ink, brAccent_);
        DrawTextEndEllipsis(compositor_, small_fmt, brAccent_.get(), vm.status.active_pane_label,
            sb.pane_who_label.left, y, sb.pane_who_label.right - sb.pane_who_label.left, status_height_);
        MakeBrush(dc, theme.text_secondary, brTextSecondary_);
        DrawTextRect(dc, small_fmt, brTextSecondary_.get(), L" \u00B7 ",
            sb.pane_who_sep.left, y, sb.pane_who_sep.right - sb.pane_who_sep.left, status_height_);
        MakeBrush(dc, theme.accent, brAccent_);
    }
    D2D1_COLOR_F status_ink = bar_glass ? WithAlpha(theme.text, 0.92f) : theme.text_secondary;
    MakeBrush(dc, status_ink, brTextSecondary_);
    DrawGlassTextEndEllipsis(small_fmt, brTextSecondary_.get(), path::FriendlyPathText(vm.status.status_text),
        sb.status_label.left, y, sb.status_label.right - sb.status_label.left, status_height_);
    if (sb.git_chip.right > sb.git_chip.left) {
        const auto& g = sb.git_chip;
        if (IsHovered(vm, HitTestResult::StatusBarGit) && !glass_style_.Draw(GlassPart::Hover, g, true)) {
            MakeBrush(dc, theme.fill_hover, brFillHover_);
            FillRoundedRect(dc, brFillHover_.get(), g.left, g.top, g.right - g.left, g.bottom - g.top, 5.0f * scale_);
        }
        small_fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        DrawGlassTextEndEllipsis(small_fmt, brTextSecondary_.get(), vm.status.git_text,
            g.left, y, g.right - g.left, status_height_);
        small_fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    for (size_t i = 0; i < sb.extension_chips.size() && i < vm.status.extension_items.size(); ++i) {
        // Plugin items: a hover plate when clickable, the icon, then the text, both in the item's tone.
        const auto& chip = sb.extension_chips[i];
        if (chip.right <= chip.left) continue;
        const auto& item = vm.status.extension_items[i];
        if (item.clickable && IsHovered(vm, HitTestResult::StatusBarExtension, static_cast<int>(i)) &&
            !glass_style_.Draw(GlassPart::Hover, chip, true)) {
            MakeBrush(dc, theme.fill_hover, brFillHover_);
            FillRoundedRect(dc, brFillHover_.get(), chip.left, chip.top, chip.right - chip.left, chip.bottom - chip.top, 5.0f * scale_);
        }
        const D2D1_COLOR_F ink = ExtensionToneInk(item.tone, theme, theme.text_secondary);
        float left = chip.left + 7.0f * scale_;
        if (item.icon) {
            const float mid = (chip.top + chip.bottom) * 0.5f;
            DrawExtensionIcon(dc, item.icon, D2D1::RectF(left, mid - 7.0f * scale_, left + 14.0f * scale_, mid + 7.0f * scale_),
                              ink, &theme, std::max(1.0f, 1.2f * scale_));
            left += 14.0f * scale_ + (item.text.empty() ? 0.0f : 5.0f * scale_);
        }
        if (!item.text.empty()) {
            MakeBrush(dc, ink, brAccent_);
            DrawGlassTextEndEllipsis(small_fmt, brAccent_.get(), item.text,
                left, y, std::max(0.0f, chip.right - 7.0f * scale_ - left), status_height_);
        }
    }
    if (!sb.extension_chips.empty()) MakeBrush(dc, theme.accent, brAccent_);
    if (!vm.status.selection_text.empty()) DrawGlassTextEndEllipsis(small_fmt, brTextSecondary_.get(), vm.status.selection_text,
        sb.selection_label.left, y, sb.selection_label.right - sb.selection_label.left, status_height_);

    if (bar_glass && !IsHighContrast()) {
        theme = MakeGlassZoneTheme(glass_base_theme_, right_sb_m, true, GlassZoneRole::Chrome);
        bar_dark = ThemeIsDark(theme);
        ApplyZoneSurface(theme, true, right_sb_m.recommended_veil_alpha);
        status_ink = WithAlpha(theme.text, 0.92f);
    }
    const float rightReserved = sb.right_reserved;
    if (vm.status.query_cancellable) {
        DrawButton(sb.cancel_search, theme,
            IsHovered(vm, HitTestResult::StatusBarCancelSearch) ? theme.fill_hover : kTransparent,
            kIconCloseSmall, L"×", theme.text_secondary, true, true, 0.62f);
    }
    if (!centered_progress && !vm.status.performance_text.empty()) {
        const std::wstring& perfText = rect.right < 1100.0f * scale_
            ? vm.status.performance_compact_text : vm.status.performance_text;
        const float perfWidth = std::min(std::max(0.0f, rightReserved - sb.pad),
            MeasureTextWidth(factory, small_fmt, perfText) + 16.0f * scale_);
        small_fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        MakeBrush(dc, status_ink, brTextSecondary_);
        DrawTextRect(dc, small_fmt, brTextSecondary_.get(), perfText,
            rect.right - rightReserved, y, perfWidth, status_height_);
        small_fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    } else if (!centered_progress && !vm.status.hint_text.empty()) {
        const float cancelWidth = vm.status.query_cancellable ? sb.cancel_search.right - sb.cancel_search.left + 8.0f * scale_ : 0.0f;
        const bool hasAction = sb.hint_action.right > sb.hint_action.left;
        const float actionWidth = hasAction ? sb.hint_action.right - sb.hint_action.left + 8.0f * scale_ : 0.0f;
        const float hintWidth = std::max(0.0f, rightReserved - sb.pad - cancelWidth - actionWidth);
        small_fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        MakeBrush(dc, status_ink, brTextSecondary_);
        DrawTextRect(dc, small_fmt, brTextSecondary_.get(), vm.status.hint_text,
            rect.right - rightReserved, y, hintWidth, status_height_);
        small_fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        if (hasAction) {
            // A soft accent chip: it reads as "you can click this", not as a warning.
            const auto& a = sb.hint_action;
            auto fill = theme.accent;
            fill.a = IsHovered(vm, HitTestResult::StatusHintAction) ? 0.26f : 0.14f;
            MakeBrush(dc, fill, brFillHover_);
            FillRoundedRect(dc, brFillHover_.get(), a.left, a.top, a.right - a.left, a.bottom - a.top, 5.0f * scale_);
            MakeBrush(dc, bar_glass ? GlassAccentInk(theme.accent, bar_dark) : theme.accent, brAccentText_);
            small_fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            DrawTextRect(dc, small_fmt, brAccentText_.get(), vm.status.hint_action_text,
                a.left, y, a.right - a.left, status_height_);
            small_fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }

    // Query/update activity shares the compact status area with operation summaries.
    const float taskX = sb.task.left;
    const float taskRight = sb.task.right;
    if (centered_progress) {
        const auto& progress_text = vm.status.query_active ? vm.status.query_text : vm.status.task_text;
        const float progress_value = vm.status.query_active ? vm.status.query_progress : vm.status.task_progress / 100.0f;
        const float taskWidth=std::max(0.0f,taskRight-taskX);
        const float trackWidth=std::min(100*scale_,taskWidth*0.30f);
        const float queryGap=std::min(8*scale_,taskWidth-trackWidth);
        const float textWidth=std::min(MeasureTextWidth(factory,small_fmt,progress_text),
            std::max(0.0f,taskWidth-trackWidth-queryGap));
        const float trackX=taskRight-trackWidth;
        const float textX=std::max(taskX,trackX-queryGap-textWidth);
        MakeBrush(dc,theme.accent,brAccentText_);
        DrawTextEndEllipsis(compositor_, small_fmt,brAccentText_.get(),progress_text,
            textX,y,textWidth,status_height_);
        fluent::ProgressSpec progress;
        progress.bounds=D2D1::RectF(trackX,y,std::min(taskRight,trackX+trackWidth),y+status_height_);
        progress.value=std::clamp(progress_value,0.0f,1.0f);
        progress.indeterminate=progress_value<0.0f;
        progress.animation_progress=static_cast<float>(GetTickCount64()%1952)/1952.0f;
        painter_.DrawProgressBar(progress);
    } else if (!vm.status.task_text.empty() || vm.status.task_progress >= 0.0f ||
               vm.status.task_active) {
        DrawTaskPill(vm, D2D1::RectF(taskX, y, taskRight, y + status_height_), theme);
    } else {
        task_pill_was_active_ = false;
        task_pill_spinning_ = false;
        task_pill_done_at_ = 0;
    }

}

namespace {
// Clockwise arc starting at start_deg (0 = 12 o'clock).
void DrawRingArc(ID2D1DeviceContext* dc, ID2D1Brush* brush, D2D1_POINT_2F c, float r,
                 float start_deg, float sweep_deg, float stroke) {
    if (!dc || !brush || sweep_deg <= 0.5f) return;
    if (sweep_deg >= 359.5f) {
        dc->DrawEllipse(D2D1::Ellipse(c, r, r), brush, stroke);
        return;
    }
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    ComPtr<ID2D1PathGeometry> geometry;
    if (!factory.get() || FAILED(factory->CreatePathGeometry(&geometry))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geometry->Open(&sink))) return;
    auto at = [&](float deg) {
        const float a = (deg - 90.0f) * 3.14159265f / 180.0f;
        return D2D1::Point2F(c.x + r * std::cos(a), c.y + r * std::sin(a));
    };
    sink->BeginFigure(at(start_deg), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(at(start_deg + sweep_deg), D2D1::SizeF(r, r), 0.0f,
        D2D1_SWEEP_DIRECTION_CLOCKWISE,
        sweep_deg > 180.0f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) return;
    ID2D1StrokeStyle* style = nullptr;
    dc->DrawGeometry(geometry.get(), brush, stroke, style);
}
} // namespace

void MainRenderer::DrawFloatingTaskPill(const WindowViewModel& vm, const D2D1_RECT_F& full,
                                        const Theme& theme) {
    for (auto& action : task_action_rects_) action = {};
    if (vm.status.task_text.empty() && vm.status.task_progress < 0.0f && !vm.status.task_active) {
        task_pill_rect_ = {};
        task_pill_was_active_ = false;
        task_pill_spinning_ = false;
        task_pill_done_at_ = 0;
        return;
    }
    const D2D1_RECT_F content = ContentRect(full.right, full.bottom);
    const float pad = 12.0f * scale_;
    const float h = 28.0f * scale_;
    const D2D1_RECT_F area = D2D1::RectF(content.left + pad, content.bottom - pad - h,
                                         content.right - pad, content.bottom - pad);
    DrawTaskPill(vm, area, theme, true);
}

void MainRenderer::DrawTaskPill(const WindowViewModel& vm, const D2D1_RECT_F& area,
                                const Theme& theme, bool floating) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    IDWriteFactory2* factory = compositor_->DwriteFactory();
    IDWriteTextFormat* fmt = compositor_->SmallFormat();
    const ULONGLONG now = GetTickCount64();
    if (task_pill_id_ != vm.status.task_id) {
        task_pill_id_ = vm.status.task_id;
        task_pill_done_at_ = 0;
        task_pill_pop_at_ = 0;
        task_pill_was_active_ = false;
    }
    const bool active = vm.status.task_active;
    // Edge-detect completion: running -> finished without error shows the check.
    if (active) {
        task_pill_was_active_ = true;
        task_pill_done_at_ = 0;
    } else if (task_pill_was_active_) {
        task_pill_was_active_ = false;
        task_pill_done_at_ = vm.status.task_failed ? 0 : now;
        task_pill_animate_ = motion::SystemAnimationsEnabled();
        if (task_pill_animate_ && (!vm.status.task_failed || vm.status.task_failed_items > 0))
            task_pill_pop_at_ = now;
    }
    // Partial failure: red until the next
    // operation, the click opens the list.
    const bool bad = !active && (vm.status.task_failed || vm.status.task_failed_items > 0);
    if (task_pill_pop_at_ != 0 && now - task_pill_pop_at_ >= kTaskPillPopMs) task_pill_pop_at_ = 0;
    float strength = 1.0f;
    const bool done = !active && !bad && !vm.status.task_failed;
    const bool offers = done && (vm.status.task_can_undo || vm.status.task_can_open);
    task_pill_hold_ms_ = kTaskPillActionsMs;
    for (auto& action : task_action_rects_) action = {};
    if (done && task_pill_done_at_ == 0) task_pill_done_at_ = now;
    const bool compact = done && now - task_pill_done_at_ >= task_pill_hold_ms_;
    const bool show_actions = offers && !compact;
    const std::wstring undo_label = l10n::Get(l10n::StringId::Undo);
    const std::wstring open_label = l10n::Get(l10n::StringId::OpLocateShort);
    const std::wstring resume_label = l10n::Get(l10n::StringId::OpResume);
    const float action_pad = 6.0f * scale_;
    float undo_w = show_actions && vm.status.task_can_undo
        ? MeasureTextWidth(factory, fmt, undo_label) + action_pad * 2.0f : 0.0f;
    float open_w = show_actions && vm.status.task_can_open
        ? MeasureTextWidth(factory, fmt, open_label) + action_pad * 2.0f : 0.0f;
    float resume_w = active && vm.status.task_paused
        ? MeasureTextWidth(factory, fmt, resume_label) + action_pad * 2.0f : 0.0f;
    // Keep room for a readable summary before optional actions. On a
    // narrow strip the primary pill still opens details and those actions.
    const float label_reserve = !compact && !vm.status.task_text.empty() ? 72.0f : 0.0f;
    const float action_budget = std::max(0.0f, area.right - area.left - (44.0f + label_reserve) * scale_);
    if (undo_w + open_w + resume_w > action_budget) undo_w = 0.0f;
    if (open_w + resume_w > action_budget) open_w = 0.0f;
    if (resume_w > action_budget) resume_w = 0.0f;
    const float actions_w = undo_w + open_w + resume_w > 0.0f
        ? undo_w + open_w + resume_w + 4.0f * scale_ : 0.0f;
    const bool indeterminate = active && !vm.status.task_paused && vm.status.task_progress < 0.0f;
    task_pill_spinning_ = indeterminate;

    const std::wstring& text = vm.status.task_text;
    const float area_w = std::max(0.0f, area.right - area.left);
    float cy = (area.top + area.bottom) * 0.5f;
    const float pill_h = std::min(area.bottom - area.top - 4.0f * scale_, 22.0f * scale_);
    // Completed operations retain a compact, clickable state icon.
    // file_ops_mockup .pill .ring: 14 DIP, a 2.5 DIP band.
    const float ring_d = 14.0f * scale_ * (active || bad ? 1.0f : done ? strength : 0.0f);
    const float pad_l = 9.0f * scale_ * strength;
    const float pad_r = 10.0f * scale_ * strength;
    const float gap = compact ? 0.0f : 6.0f * scale_ * (active || bad ? 1.0f : done ? strength : 0.0f);
    const float text_w = compact || text.empty() ? 0.0f : MeasureTextWidth(factory, fmt, text);
    // .pill .count: "+N" operations queued behind this one, an accent badge
    // 16 DIP tall after the words (running only).
    const std::wstring queued = active && !vm.status.task_paused && vm.status.task_queued > 0
        ? L"+" + std::to_wstring(vm.status.task_queued) : std::wstring();
    const float queued_text_w = queued.empty() ? 0.0f : MeasureTextWidth(factory, fmt, queued);
    const float queued_w = queued.empty() ? 0.0f : std::max(16.0f * scale_, queued_text_w + 8.0f * scale_);
    const float queued_room = queued_w > 0.0f ? queued_w + 7.0f * scale_ : 0.0f;
    const float pill_w = std::min(area_w, pad_l + ring_d + gap + text_w + queued_room + actions_w +
                                          (actions_w > 0.0f ? 4.0f * scale_ - pad_r : 0.0f) + pad_r + 1.0f);
    if (floating && vm.pane.selected_count > 0 && !vm.toolbar_drop_mode) {
        const float w = static_cast<float>(compositor_->Width());
        const float h = static_cast<float>(compositor_->Height());
        const auto selection = FloatingSelectionChip(w, h, vm.pane.selected_count,
            static_cast<int>(vm.selection_actions.size()));
        const float rim = 2.0f * scale_;
        if (selection.chip.right > selection.chip.left) {
            const auto plate = FloatingSelectionCard(selection.chip);
            if (area.left + pill_w + rim > plate.left && area.left - rim < plate.right &&
                cy - pill_h * 0.5f - rim < plate.bottom && cy + pill_h * 0.5f + rim > plate.top) {
                const float above = plate.top - 8.0f * scale_ - pill_h * 0.5f;
                const float min_y = ContentRect(w, h).top + 4.0f * scale_ + pill_h * 0.5f + rim;
                if (above >= min_y) cy = above;
            }
        }
    }
    // Right after the counts and the history capsule, like the mockup's
    // #pillSlot; the hint keeps the far right.
    const D2D1_RECT_F pill = D2D1::RectF(area.left, cy - pill_h * 0.5f,
                                         area.left + pill_w, cy + pill_h * 0.5f);
    task_pill_rect_ = pill;
    const bool hovered = IsHovered(vm, HitTestResult::StatusBarTask);
    // State ink (file_ops_mockup --ok / --warn / --danger): accent running,
    // warning paused, success done, danger partial. Running sits on the
    // neutral hover wash, the others on their soft fills.
    const bool pill_dark = ThemeIsDark(theme);
    const MockupInk mk = MakeMockupInk(theme, pill_dark);
    const bool paused = active && vm.status.task_paused;
    const D2D1_COLOR_F tone = bad ? mk.danger : done ? mk.ok : paused ? mk.warn : mk.accent_fg;
    // HTML pillIn: .85 -> 1.06 at 60% -> 1, over 400 ms.
    D2D1_MATRIX_3X2_F saved_transform{};
    // Also while running: the card shrank into the pill (PopTaskPill).
    const bool popping = task_pill_pop_at_ != 0;
    if (popping) {
        const float t = std::clamp(static_cast<float>(now - task_pill_pop_at_) / kTaskPillPopMs, 0.0f, 1.0f);
        const float k = t < 0.6f ? 0.85f + 0.21f * OperationFlightEase(t / 0.6f, true)
                                 : 1.06f - 0.06f * OperationFlightEase((t - 0.6f) / 0.4f, true);
        dc->GetTransform(&saved_transform);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(k, k, D2D1::Point2F((pill.left + pill.right) * 0.5f, cy)) *
                         saved_transform);
    }

    const auto fill = bad ? mk.danger_soft : done ? mk.ok_soft : paused ? mk.warn_soft
        : hovered ? theme.fill_pressed : theme.fill_hover;
    const bool high_contrast = IsHighContrast();
    const auto base = WithAlpha(high_contrast ? theme.bg : theme.surface_flyout, 1.0f);
    const auto plate = high_contrast ? base : BlendOver(fill, base);
    const auto label_ink = high_contrast ? theme.text : OperationPlateInk(theme.text, plate);
    const auto button_ink = high_contrast ? theme.text : OperationPlateInk(mk.accent_fg, plate);
    if (floating && pill_w > 0.0f && pill_h > 0.0f) {
        const float out = 2.0f * scale_;
        const auto rim = D2D1::RectF(pill.left - out, pill.top - out, pill.right + out, pill.bottom + out);
        painter_.FillRoundedRect(rim, pill_h * 0.5f + out, theme.stroke_card);
    }
    dc->PushAxisAlignedClip(pill, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (strength > 0.0f) {
        painter_.FillRoundedRect(pill, pill_h * 0.5f, plate);
        // .pill:hover: a hairline ring on top of the wash.
        if (hovered) painter_.StrokeRoundedRect(pill, pill_h * 0.5f, theme.stroke_card);
        if (active && !paused && vm.status.task_progress >= 0.0f) {
            // .pill .bar: the 2 DIP progress line along the bottom, kept
            // inside the rounded ends.
            const float inset = pill_h * 0.5f;
            const float span = std::max(0.0f, pill_w - inset * 2.0f);
            const float value = std::clamp(vm.status.task_progress / 100.0f, 0.0f, 1.0f);
            if (span * value > 0.5f)
                painter_.FillRoundedRect(D2D1::RectF(pill.left + inset, pill.bottom - 2.0f * scale_,
                                                     pill.left + inset + span * value, pill.bottom), scale_, mk.accent_fg);
        }
    }
    float text_x = pill.left + pad_l;
    if (ring_d > 0.5f) {
        const D2D1_POINT_2F c = D2D1::Point2F(pill.left + pad_l + ring_d * 0.5f, cy);
        const float r = ring_d * 0.5f - 1.25f * scale_;
        const float stroke = 2.5f * scale_;
        if (bad) {
            DrawIconText(c.x - ring_d * 0.5f - 2.0f * scale_, cy - ring_d * 0.5f - 2.0f * scale_,
                         ring_d + 4.0f * scale_, ring_d + 4.0f * scale_,
                         L"\xE7BA", L"!", tone, 0.82f);
        } else if (done) {
            D2D1_COLOR_F accent = tone;
            accent.a = std::max(strength, 0.0f);
            DrawIconText(c.x - ring_d * 0.5f - 2.0f * scale_, cy - ring_d * 0.5f - 2.0f * scale_,
                         ring_d + 4.0f * scale_, ring_d + 4.0f * scale_,
                         L"\xE73E", L"\u2713", accent, 0.82f);
        } else {
            // Track: the mockup's --divider, a touch firmer so it reads on the wash.
            MakeBrush(dc, WithAlpha(theme.text, pill_dark ? 0.14f : 0.12f), brStrokeDivider_);
            dc->DrawEllipse(D2D1::Ellipse(c, r, r), brStrokeDivider_.get(), stroke);
            MakeBrush(dc, tone, brAccentHover_);
            ID2D1SolidColorBrush* const tone_brush = brAccentHover_.get();
            if (tone_brush) {
                if (indeterminate) {
                    const float spin = static_cast<float>(now % 1000) * 0.36f;
                    DrawRingArc(dc, tone_brush, c, r, spin, 90.0f, stroke);
                } else {
                    const float value = std::clamp(vm.status.task_progress / 100.0f, 0.0f, 1.0f);
                    DrawRingArc(dc, tone_brush, c, r, 0.0f, std::max(value * 360.0f, 12.0f), stroke);
                }
            }
            // Shared frame brushes go back to their theme colours.
            MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
            MakeBrush(dc, theme.accent_hover, brAccentHover_);
        }
        text_x += ring_d + gap;
    }
    if (!compact && !text.empty()) {
        // .pill: the words in the normal text colour; state lives in the
        // icon and the wash.
        MakeBrush(dc, label_ink, brAccentText_);
        const float text_right = (actions_w > 0.0f ? pill.right - actions_w
                                                   : pill.right - pad_r + 1.0f) - queued_room;
        DrawTextEndEllipsis(dc, factory, fmt, brAccentText_.get(), text, text_x, pill.top,
                            std::max(0.0f, text_right - text_x), pill_h);
    }
    if (queued_w > 0.0f && pill_w > queued_room + pad_l + ring_d + pad_r) {
        const D2D1_RECT_F badge = D2D1::RectF(pill.right - pad_r - queued_w, cy - 8.0f * scale_,
                                              pill.right - pad_r, cy + 8.0f * scale_);
        painter_.FillRoundedRect(badge, 8.0f * scale_, theme.accent);
        MakeBrush(dc, high_contrast ? theme.accent_text : OperationPlateInk(theme.accent_text, theme.accent), brAccentText_);
        DrawTextEndEllipsis(dc, factory, fmt, brAccentText_.get(), queued,
                            badge.left + (queued_w - queued_text_w) * 0.5f, pill.top, queued_text_w + 1.0f, pill_h);
    }
    if (actions_w > 0.0f) {
        // .pill .act: accent text buttons at the right end, 定位 before 撤销
        // as in the mockup; the card colour on hover.
        float x = pill.right - 4.0f * scale_ - open_w - undo_w - resume_w;
        const float top = pill.top + 2.0f * scale_;
        const float bottom = pill.bottom - 2.0f * scale_;
        const std::wstring* labels[3] = { &undo_label, &open_label, &resume_label };
        const float widths[3] = { undo_w, open_w, resume_w };
        constexpr int order[3] = { 1, 0, 2 };
        for (const int i : order) {
            if (widths[i] <= 0.0f) continue;
            const D2D1_RECT_F button = D2D1::RectF(x, top, x + widths[i], bottom);
            task_action_rects_[i] = button;
            if (IsHovered(vm, HitTestResult::StatusBarTask, -1, i))
                painter_.FillRoundedRect(button, (bottom - top) * 0.5f, theme.surface_card);
            MakeBrush(dc, button_ink, brAccentText_);
            DrawTextEndEllipsis(dc, factory, fmt, brAccentText_.get(), *labels[i], x + action_pad, pill.top,
                                widths[i] - action_pad * 2.0f + 1.0f, pill_h);
            x += widths[i];
        }
    }
    dc->PopAxisAlignedClip();
    if (popping) dc->SetTransform(saved_transform);
}

void MainRenderer::UpdateTabLayout(const WindowViewModel& vm, float width) {
    const auto strip = ComputeTabStrip(vm, width);
    tab_rows_mode_ = vm.tab_layout;
    title_bar_height_ = (embedded_ ? embedded_top_dip_ :
        TitleAddress() ? std::round(kTitleBarHeight * typography::UiChromeScale()) :
        TabStripShown() ? TabRowDip() * static_cast<float>(strip.rows) : TabRowDip()) * scale_;
}

MainRenderer::TabStripMetrics MainRenderer::ComputeTabStrip(
    const WindowViewModel& vm, float window_w) const {
    TabStripMetrics m;

    const TitleChrome chrome = MakeTitleChrome(window_w, scale_, title_bar_height_, ui_chrome_.title_buttons, CaptionCellDip(glass_style_.Active() && !IsHighContrast()));
    m.x0 = TitleBrandWidth(vm, window_w) + margin_;
    // However many tabs are open, a stretch of title bar right of the "+"
    // button stays empty so the window can still be grabbed there; tabs
    // compact that much earlier instead.
    constexpr float kTabDragReserveDip = 56.0f;
    const float tabsRight = chrome.windows_left - (8.0f + kTabDragReserveDip) * scale_;

    // Group chips: one at the start of each consecutive same-group run. Their
    // widths come out of the strip budget before tabs are sized; positions
    // are resolved in the second pass once the tab pitch is known.
    const float chipGap = 4.0f * scale_;
    float chipsTotal = 0.0f;
    IDWriteTextFormat* chipFmt = compositor_ ? compositor_->SmallFormat() : nullptr;
    for (size_t i = 0; i < vm.tabs.size(); ++i) {
        const int g = vm.tabs[i].group;
        const bool runStart = g >= 0 && (i == 0 || vm.tabs[i - 1].group != g);
        if (!runStart) continue;
        float cw = 8.0f * scale_; // unnamed group: slim color bar
        if (g < static_cast<int>(vm.tab_groups.size()) &&
            !vm.tab_groups[static_cast<size_t>(g)].name.empty()) {
            const float tw = std::min(88.0f * scale_,
                MeasureTextWidth(compositor_->DwriteFactory(), chipFmt,
                                 vm.tab_groups[static_cast<size_t>(g)].name));
            cw = tw + 16.0f * scale_; // Edge-style block: text + side padding
        }
        TabStripMetrics::Chip chip;
        chip.width = cw;
        chip.group = g;
        chipsTotal += cw + chipGap;
        m.chips.push_back(chip);
    }
    m.extra.assign(vm.tabs.size(), 0.0f);

    if (vm.tab_layout != 0 && TabStripShown() && !embedded_) {
        std::vector<TabRowItem> items;
        std::vector<size_t> tab_slots;
        std::vector<size_t> chip_slots;
        size_t chip_index = 0;
        int active = -1;
        for (size_t i = 0; i < vm.tabs.size(); ++i) {
            const auto& tab = vm.tabs[i];
            const float width = tab.pinned ? (vm.show_pinned_tab_names ? kTabPinnedNamedW : 36.0f) : 56.0f +
                MeasureTextWidth(compositor_->DwriteFactory(), compositor_->SmallFormat(), tab.title) / scale_;
            if (tab.group >= 0 && (i == 0 || vm.tabs[i - 1].group != tab.group) && chip_index < m.chips.size()) {
                chip_slots.push_back(items.size());
                items.push_back({m.chips[chip_index++].width / scale_ + 4.0f, true, false});
            }
            tab_slots.push_back(items.size());
            items.push_back({width, tab.pinned, tab.hidden});
            if (tab.active) active = static_cast<int>(items.size() - 1);
        }
        items.push_back({34.0f,true,false});
        const auto layout = ComputeTabRows(items, (window_w - 32.0f * scale_) / scale_,
            m.x0 / scale_, tabsRight / scale_, vm.tab_layout == 1,
            vm.tab_max_rows, tab_first_row_, active, active != tab_scroll_active_ ||
                window_w != tab_rows_width_ || vm.tab_layout != tab_rows_mode_ || vm.tab_max_rows != tab_rows_limit_);
        tab_rows_width_ = window_w; tab_rows_mode_ = vm.tab_layout; tab_rows_limit_ = vm.tab_max_rows;
        tab_first_row_ = layout.first_row;
        tab_scroll_active_ = active;
        m.rows = layout.visible_rows;
        m.total_rows = layout.rows;
        m.y = 4.0f * scale_;
        m.h = (TabRowDip() - 4.0f) * scale_;
        m.pitch = 120.0f * scale_;
        for (size_t i = 0; i < chip_slots.size(); ++i) {
            const auto& slot = layout.slots[chip_slots[i]];
            const int row = layout.VisibleRow(slot.row);
            m.chips[i].left = slot.x * scale_;
            m.chips[i].top = row < 0 ? -100.0f * scale_ : m.y + (static_cast<float>(row) * TabRowDip()) * scale_;
        }
        m.item_rects.resize(vm.tabs.size());
        for (size_t i = 0; i < vm.tabs.size(); ++i) {
            const auto& slot = layout.slots[tab_slots[i]];
            const int row = layout.VisibleRow(slot.row);
            if (row < 0) continue;
            const float top = m.y + (static_cast<float>(row) * TabRowDip()) * scale_;
            m.item_rects[i] = D2D1::RectF(slot.x * scale_, top,
                (slot.x + (std::max)(0.5f, slot.width - 2.0f)) * scale_, top + m.h);
        }
        const auto& plus=layout.slots.back();
        const int plus_row=layout.VisibleRow(plus.row);
        m.new_x=plus.x*scale_;
        m.new_y=plus_row<0 ? -100*scale_ : m.y+(plus_row*TabRowDip())*scale_;
        return m;
    }

    const float newW = 32.0f * scale_;
    const float gross = std::max(0.0f, tabsRight - m.x0 - 36.0f * scale_);
    if (chipsTotal > std::max(0.0f, gross - 72.0f * scale_) && !m.chips.empty()) {
        const float budget = std::max(0.0f, gross - 72.0f * scale_);
        const float per_chip = budget / static_cast<float>(m.chips.size());
        chipsTotal = 0.0f;
        for (auto& chip : m.chips) {
            chip.width = std::max(0.0f, per_chip - chipGap);
            if (chip.width > 0.0f) chipsTotal += chip.width + chipGap;
        }
    }
    const float available = std::max(0.0f, gross - chipsTotal);
    size_t visibleCount = 0;
    size_t pinnedCount = 0; // visible pinned tabs get a fixed narrow slot
    int active_any = -1;
    for (size_t i = 0; i < vm.tabs.size(); ++i) {
        const auto& t = vm.tabs[i];
        if (t.hidden) continue;
        if (t.pinned) ++pinnedCount; else ++visibleCount;
        if (t.active) active_any = static_cast<int>(i);
        if (t.active && !t.pinned) m.active = static_cast<int>(i);
    }
    const float pinnedW = (vm.show_pinned_tab_names ? kTabPinnedNamedW : kTabPinnedW) * scale_;
    m.pinned_w = pinnedW;
    const float pinnedTotal = static_cast<float>(pinnedCount) * (pinnedW + control_gap_);
    const float spare = std::max(0.0f, available - pinnedTotal);
    const float minW = kTabMinW * scale_;
    const float normalW = visibleCount == 0 ? 0.0f
        : spare / static_cast<float>(visibleCount) - control_gap_;
    if (visibleCount == 0 || normalW >= minW) {
        // Each tab as wide as its own title needs (效果图 v3). When they do
        // not all fit, the widest give way first: one cap shared by the
        // long titles, short ones keep their size (water filling).
        std::vector<float> fit;
        fit.reserve(visibleCount);
        m.widths.assign(vm.tabs.size(), 0.0f);
        for (size_t i = 0; i < vm.tabs.size(); ++i) {
            if (vm.tabs[i].hidden || vm.tabs[i].pinned) continue;
            m.widths[i] = TabFitWidth(vm.tabs[i]);
            fit.push_back(m.widths[i]);
        }
        const float budget = spare - static_cast<float>(visibleCount) * control_gap_;
        const auto capFor = [](std::vector<float> titles, float room) {
            float cap = std::numeric_limits<float>::max();
            std::sort(titles.begin(), titles.end());
            float below = 0.0f;  // sum of the titles narrower than the cap
            for (size_t k = 0; k < titles.size(); ++k) {
                const float share = (room - below) / static_cast<float>(titles.size() - k);
                if (titles[k] > share) return share;
                below += titles[k];
            }
            return cap;
        };
        float cap = capFor(fit, budget);
        // Squeezed, the active tab still keeps its whole title when the
        // others can give it that room without dropping below the minimum.
        float activeW = 0.0f;
        if (cap < kTabMaxW * scale_ && m.active >= 0 && visibleCount > 1) {
            const float own = m.widths[static_cast<size_t>(m.active)];
            std::vector<float> others;
            for (size_t i = 0; i < m.widths.size(); ++i)
                if (m.widths[i] > 0.0f && static_cast<int>(i) != m.active) others.push_back(m.widths[i]);
            const float rest = capFor(others, budget - own);
            if (rest >= minW) { activeW = own; cap = rest; }
        }
        cap = std::clamp(cap, minW, kTabMaxW * scale_);
        if (tab_freeze_w_ > 0.0f && tab_freeze_w_ < cap && visibleCount <= tab_freeze_count_)
            cap = tab_freeze_w_;  // recently closed: keep the widths the pointer was aiming at
        m.capped = false;
        m.w = 0.0f;
        for (size_t i = 0; i < m.widths.size(); ++i) {
            float& w = m.widths[i];
            if (w <= 0.0f) continue;
            if (static_cast<int>(i) == m.active && activeW > 0.0f) continue;
            if (w > cap + 0.5f) m.capped = true;
            w = std::floor((std::min)(w, cap));
            m.w = (std::max)(m.w, w);
        }
        if (m.w <= 0.0f) m.w = minW;
        m.cap = cap;
        m.active_w = m.active >= 0 ? m.widths[static_cast<size_t>(m.active)] : m.w;
    } else {
        // Crowded: tabs stop shrinking at the minimum and keep their titles;
        // the strip scrolls instead (Edge's scrollable tab strip). The active
        // tab always shows close, so it gets that room on top.
        m.w = minW;
        m.active_w = m.active >= 0 ? kTabActiveMinW * scale_ : m.w;
        m.overflow = true;
    }
    if (m.active < 0) m.active_w = m.w;
    m.y = 4.0f * scale_;
    m.new_y = m.y;
    m.h = !TitleAddress() && !embedded_ ? (TabRowDip() - 4.0f) * scale_ : title_bar_height_ - 8.0f * scale_;
    // Drag math counts in slots of the active tab (see TabPitchPx).
    m.pitch = (active_any >= 0 && vm.tabs[static_cast<size_t>(active_any)].pinned ? pinnedW
               : m.active_w > 0.0f ? m.active_w : m.w) + control_gap_;
    const float stripLeft = m.x0;
    if (m.overflow && vm.tab_overflow_list && !embedded_) {
        // 收进列表 (mockup tabLayout 'list'): one row that never scrolls. The
        // tabs that do not fit wait in the 「⧉ N」 list after the last one;
        // the active tab always stays in the row.
        const float listW = kTabSwitcherDip * scale_;
        const float span = std::max(0.0f, tabsRight - newW - listW - 8.0f * scale_ - stripLeft - chipsTotal);
        const float activeMin = kTabActiveMinW * scale_;
        const auto slot = [&](size_t i) {
            return vm.tabs[i].pinned ? pinnedW : static_cast<int>(i) == m.active ? activeMin : minW;
        };
        std::vector<char> inRow(vm.tabs.size(), 0);
        float used = 0.0f;
        for (size_t i = 0; i < vm.tabs.size(); ++i) {
            if (vm.tabs[i].hidden) continue;
            if (used + slot(i) > span) break;
            used += slot(i) + control_gap_;
            inRow[i] = 1;
        }
        if (active_any >= 0 && !inRow[static_cast<size_t>(active_any)]) {
            const size_t a = static_cast<size_t>(active_any);
            for (size_t i = vm.tabs.size(); i-- > 0 && used + slot(a) > span;) {
                if (!inRow[i] || vm.tabs[i].pinned) continue;
                inRow[i] = 0;
                used -= slot(i) + control_gap_;
            }
            inRow[a] = 1;
        }
        // The row's tabs share the room, up to the usual maximum width.
        size_t flexible = 0;
        float fixed = 0.0f;
        bool activeInRow = false;
        for (size_t i = 0; i < vm.tabs.size(); ++i) {
            if (!inRow[i]) continue;
            if (vm.tabs[i].pinned) fixed += pinnedW + control_gap_;
            else ++flexible;
            if (static_cast<int>(i) == m.active) activeInRow = true;
        }
        float tabW = flexible ? (span - fixed) / static_cast<float>(flexible) - control_gap_ : minW;
        m.active_w = std::min(kTabMaxW * scale_, std::max(tabW, minW));
        if (activeInRow && tabW < activeMin) {
            m.active_w = activeMin;
            tabW = flexible > 1 ? (span - fixed - activeMin - control_gap_) / static_cast<float>(flexible - 1) - control_gap_ : minW;
        }
        m.w = std::clamp(tabW, minW, kTabMaxW * scale_);
        if (!activeInRow) m.active_w = m.w;
        m.item_rects.assign(vm.tabs.size(), D2D1_RECT_F{});
        float x = stripLeft;
        size_t chipAt = 0;
        for (size_t i = 0; i < vm.tabs.size(); ++i) {
            const int g = vm.tabs[i].group;
            if (g >= 0 && (i == 0 || vm.tabs[i - 1].group != g) && chipAt < m.chips.size()) {
                bool anyInRow = false, folded = true;  // a folded group keeps its chip
                for (size_t k = i; k < vm.tabs.size() && vm.tabs[k].group == g; ++k) {
                    anyInRow = anyInRow || inRow[k];
                    folded = folded && vm.tabs[k].hidden;
                }
                TabStripMetrics::Chip& chip = m.chips[chipAt++];
                if (anyInRow || folded) {
                    chip.left = x;
                    chip.top = m.y;
                    x += chip.width + chipGap;
                } else {
                    chip.top = -100.0f * scale_;
                }
            }
            if (vm.tabs[i].hidden) continue;
            if (!inRow[i]) {
                m.hidden_indices.push_back(static_cast<int>(i));
                continue;
            }
            const float w = vm.tabs[i].pinned ? pinnedW : static_cast<int>(i) == m.active ? m.active_w : m.w;
            m.item_rects[i] = D2D1::RectF(x, m.y, x + w, m.y + m.h);
            x += w + control_gap_;
        }
        const float bh = std::min(m.h, 32.0f * scale_);
        const float by = m.y + (m.h - bh) * 0.5f;
        m.overflow_button = D2D1::RectF(x, by, x + listW, by + bh);
        m.new_x = x + listW + 4.0f * scale_;
        m.new_y = m.y;
        m.end_x = x;
        m.overflow = false;
        m.widths.clear();
        m.pitch = m.w + control_gap_;
        tab_scroll_ = 0.0f;
        tab_scroll_active_ = active_any;
        return m;
    }
    if (m.overflow) {
        m.arrow_w = (std::min)(kTabScrollArrowW * scale_,
            (std::max)(0.0f, (tabsRight - newW - 4.0f * scale_ - stripLeft - 40.0f * scale_) * 0.5f));
        m.view_left = stripLeft + m.arrow_w;
        m.view_right = std::max(m.view_left, tabsRight - newW - 4.0f * scale_ - m.arrow_w);
        m.x0 = m.view_left;
    }

    // Final pass: each tab's left from the widths before it + definitive chip
    // positions. Collapsed members take no room (the chip stays visible at
    // the fold point).
    float pos = 0.0f;
    size_t chipIdx = 0;
    for (size_t i = 0; i < vm.tabs.size(); ++i) {
        const int g = vm.tabs[i].group;
        const bool runStart = g >= 0 && (i == 0 || vm.tabs[i - 1].group != g);
        if (runStart && chipIdx < m.chips.size()) {
            TabStripMetrics::Chip& chip = m.chips[chipIdx++];
            chip.top = m.y;
            chip.left = m.x0 + pos;
            pos += chip.width + chipGap;
        }
        m.extra[i] = pos - static_cast<float>(i) * m.pitch;
        if (!vm.tabs[i].hidden) pos += m.Width(vm, i) + control_gap_;
    }
    m.end_x = m.x0 + pos;
    if (m.overflow) {
        const float view = m.view_right - m.view_left;
        m.max_scroll = std::max(0.0f, m.end_x - control_gap_ - m.view_left - view);
        if (active_any >= 0 && active_any != tab_scroll_active_) {
            // A newly active tab (click, keyboard, wheel, new tab) scrolls into view.
            const size_t a = static_cast<size_t>(active_any);
            const float left = static_cast<float>(a) * m.pitch + m.extra[a];
            const float active_slot_w = m.Width(vm, a);
            // The margin never exceeds the slack around the tab, so a narrow
            // strip centres it instead of pushing its icon under the left fade;
            // the left edge wins when the tab is wider than the view.
            const float margin = std::min({m.w, view * 0.25f, std::max(0.0f, (view - active_slot_w) * 0.5f)});
            if (left + active_slot_w + margin > tab_scroll_ + view) tab_scroll_ = left + active_slot_w + margin - view;
            if (left - margin < tab_scroll_) tab_scroll_ = left - margin;
        }
        tab_scroll_ = std::clamp(tab_scroll_, 0.0f, m.max_scroll);
        m.scroll = tab_scroll_;
        m.x0 -= m.scroll;
        m.end_x -= m.scroll;
        for (auto& chip : m.chips) chip.left -= m.scroll;
        m.new_x = tabsRight - newW;
    } else {
        tab_scroll_ = 0.0f;
        m.new_x = m.end_x;
    }
    tab_scroll_active_ = active_any;
    return m;
}

float MainRenderer::TabFitWidth(const TabView& tab) const {
    IDWriteTextFormat* fmt = compositor_ ? compositor_->TabActiveFormat() : nullptr;
    if (!fmt || !compositor_->DwriteFactory()) return kTabMaxW * scale_;
    if (tab_fit_scale_ != scale_ || tab_fit_format_ != fmt || tab_fit_widths_.size() > 256) {
        tab_fit_widths_.clear();
        tab_fit_scale_ = scale_;
        tab_fit_format_ = fmt;
    }
    // The title in the active (semibold) face, so switching tabs never changes
    // a width; the icon in front and close behind (always shown at this
    // width, like .tab .x in 效果图 v3).
    auto known = tab_fit_widths_.find(tab.title);
    if (known == tab_fit_widths_.end())
        known = tab_fit_widths_.emplace(tab.title, MeasureTextWidth(compositor_->DwriteFactory(), fmt, tab.title)).first;
    const float close = kTabClosePadDip + kTabCloseSizeDip + 6.0f;
    const float w = std::ceil(known->second) +
        (kTabTitleLeftDip + close + (tab.marker_rgb ? 12.0f : 0.0f)) * scale_;
    return std::clamp(w, kTabMinW * scale_, kTabMaxW * scale_);
}

std::vector<int> MainRenderer::HiddenTitleTabs(const WindowViewModel& vm, float width) const {
    if ((!embedded_ && !TabStripShown()) || vm.tab_overflow_list) {
        // No strip (标签页 off), or 收进列表: the list holds every tab.
        std::vector<int> all;
        for (size_t i = 0; i < vm.tabs.size(); ++i)
            if (!vm.tabs[i].hidden) all.push_back(static_cast<int>(i));
        return all;
    }
    return ComputeTabStrip(vm, width).hidden_indices;
}

D2D1_RECT_F MainRenderer::TitleTabListRect(const WindowViewModel& vm, float width) const {
    if (!embedded_ && !TabStripShown()) return ToolbarLayoutAt(width, 0).tab_list;
    const TabStripMetrics strip = ComputeTabStrip(vm, width);
    return strip.hidden_indices.empty() ? D2D1_RECT_F{} : strip.overflow_button;
}

bool MainRenderer::PointInTabStrip(const WindowViewModel& vm, float window_w, float x, float y) const {
    if (!TabStripShown() || embedded_ || y < 0.0f || y >= title_bar_height_) return false;
    const TitleChrome chrome = MakeTitleChrome(window_w, scale_, title_bar_height_, ui_chrome_.title_buttons, CaptionCellDip(glass_style_.Active() && !IsHighContrast()));
    const float left = TitleBrandWidth(vm, window_w);
    return x >= left && x < chrome.group_left;
}

bool MainRenderer::ScrollTabStrip(const WindowViewModel& vm, float window_w, float x, float y,
                                  float steps) {
    if (!TabStripShown() || y < 0.0f || y >= title_bar_height_) return false;
    const TabStripMetrics m = ComputeTabStrip(vm, window_w);
    if (!m.item_rects.empty() && vm.tab_layout != 0) {
        tab_first_row_ = std::clamp(tab_first_row_ - static_cast<int>(steps), 0, m.total_rows - m.rows);
        return m.total_rows > m.rows;
    }
    if (!m.overflow || x < m.view_left - m.arrow_w || x >= m.view_right + m.arrow_w) return false;
    tab_scroll_ = std::clamp(tab_scroll_ - steps * 2.0f * (m.w + control_gap_), 0.0f, m.max_scroll);
    return true;
}

void MainRenderer::ScrollTabStripPage(const WindowViewModel& vm, float window_w, int direction) {
    const TabStripMetrics m = ComputeTabStrip(vm, window_w);
    if (!m.item_rects.empty() && vm.tab_layout != 0) {
        tab_first_row_ = std::clamp(tab_first_row_ + direction, 0, m.total_rows - m.rows);
        return;
    }
    if (!m.overflow) return;
    const float page = std::max(m.w + control_gap_, (m.view_right - m.view_left) * 0.6f);
    tab_scroll_ = std::clamp(tab_scroll_ + static_cast<float>(direction) * page, 0.0f, m.max_scroll);
}

void MainRenderer::FreezeTabWidths(const WindowViewModel& vm, float window_w) {
    tab_freeze_w_ = 0.0f;
    const TabStripMetrics m = ComputeTabStrip(vm, window_w);
    // Scrolling strips already keep their geometry; tabs that fit their
    // titles have nothing to grow into.
    if (m.overflow || !m.capped) return;
    size_t count = 0;
    for (const auto& t : vm.tabs) if (!t.hidden && !t.pinned) ++count;
    tab_freeze_w_ = m.cap;
    tab_freeze_count_ = count;
}

bool MainRenderer::ReleaseTabWidths() {
    if (tab_freeze_w_ <= 0.0f) return false;
    tab_freeze_w_ = 0.0f;
    return true;
}

} // namespace pulse::ui
