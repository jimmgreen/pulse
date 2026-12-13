// ui_sidebar.cpp — Sidebar and staging-tray deck.
#include "ui_renderer.h"
#include "glide_plate.h"
#ifdef PULSE_STARTUP_TRACE_DIAGNOSTICS
#include "../app/startup_trace.h"
#define PULSE_SIDEBAR_MARK(label) app::startup_trace::Mark(label)
#else
#define PULSE_SIDEBAR_MARK(label) ((void)0)
#endif
#include "ui_renderer_internal.h"
#include "thumbnail_artwork_layout.h"
#include "window_glass_theme.h"
#include "high_contrast_state.h"
#include "snack_style.h"
#include "../common/localization.h"
#include "tab_shape.h"
#include "command_icons.h"
#include "bloom_accent_picker.h"
#include "typography.h"
#include "../app/resource.h"
#include "../app/places.h"
#include "../app/keymap.h"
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

void RecordSidebarThumbnail(HWND window, const wchar_t* key) {
#if defined(PULSE_PICKER_INPROCESS_PROOF) || defined(PULSE_WITH_TEST_HOOKS)
    if (window) {
        const auto count = reinterpret_cast<ULONG_PTR>(GetPropW(window, key));
        SetPropW(window, key, reinterpret_cast<HANDLE>(count + 1));
    }
#else
    (void)window; (void)key;
#endif
}

PreviewDrawResult DrawSidebarContentThumbnail(ThumbnailCache& cache, ID2D1DeviceContext* dc,
    const D2D1_RECT_F& bounds, const SidebarItem& item, HWND window) {
    const auto pixels = static_cast<uint32_t>(std::ceil((std::max)(48.0f,
        (std::max)(bounds.right - bounds.left, bounds.bottom - bounds.top))));
    dc->PushAxisAlignedClip(bounds, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const auto result = cache.Draw(dc, bounds, item.icon_path, item.icon_thumbnail_attrs,
        pixels, 0, item.icon_thumbnail_modified, item.icon_thumbnail_size);
    dc->PopAxisAlignedClip();
    RecordSidebarThumbnail(window, result == PreviewDrawResult::Bitmap ? L"Pulse.SidebarThumb.Ready"
        : result == PreviewDrawResult::Pending ? L"Pulse.SidebarThumb.Pending" : L"Pulse.SidebarThumb.Failed");
    return result;
}

void DrawSidebarThumbnailCheck(fluent::Painter& painter, const D2D1_RECT_F& bounds,
    const SidebarItem& item, HWND window) {
    fluent::ControlState check;
    check.enabled = item.icon_thumbnail_check_enabled;
    check.checked = item.icon_thumbnail_checked;
    painter.DrawCheckBox(bounds, {}, check);
    RecordSidebarThumbnail(window, L"Pulse.SidebarThumb.Checks");
    if (check.checked) RecordSidebarThumbnail(window, L"Pulse.SidebarThumb.Checked");
}

// Accent insertion indicator shared by the two sidebar reorders (sections and
// quick-access pins).
void DrawSidebarInsertionLine(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush,
                              const D2D1_RECT_F& sb, float scale, float y) {
    const SidebarMetrics m = MakeSidebarMetrics(scale);
    const float th = 2.5f * scale;
    const float lx0 = sb.left + m.pad + 2.0f * scale;
    const float lx1 = sb.right - m.pad - 2.0f * scale;
    FillRoundedRect(dc, brush, lx0, y - th * 0.5f, lx1 - lx0, th, th * 0.5f);
    dc->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(lx0 + 4.0f * scale, y), 3.0f * scale, 3.0f * scale),
        brush);
}

// Sidebar motion (animation phase 7, pulse_motion_v2): the selection pill
// stretches toward the new row - its leading edge on a stiff spring, the
// trailing edge on a softer one - a hover plate glides under the pointer, and
// an item's expand chevron turns. The state lives here, per renderer; frames
// come from the renderer's frame pump (RequestMotionFrame), so idle stays
// idle: nothing ticks once everything has settled.
constexpr motion::SpringSpec kPillLead{900.0f, 60.0f};

constexpr float kPillMaxStretch = 1.9f;  // times the row height
constexpr float kHoverFadeInMs = 90.0f, kHoverFadeOutMs = 120.0f;

struct ChevronTurn {
    bool expanded = false;
    uint64_t at = 0;
};

struct SidebarMotion {
    motion::SpringRectMotion lead, hover;
    uint64_t hover_context = 0;
    float hover_alpha = 0.0f;
    D2D1_RECT_F hover_rect{}, hover_target{};
    LiquidShape hover_liquid;   // 悬停镜片的液态形变（glide_plate.h）
    int64_t hover_key = 0;
    std::wstring workspace_preview_path;
    uint64_t workspace_preview_start = 0;
    D2D1_RECT_F workspace_preview_anchor{};
    float hover_radius = 0.0f;
    uint64_t hover_last = 0;
    std::unordered_map<std::wstring, ChevronTurn> chevrons;
    // Quick-access reorder: per-row make-room offsets (px) keyed by run, the
    // held row's lift start and the last frame time for the follow filter.
    std::unordered_map<int, float> pin_offsets;
    int pin_run = -1;
    // Count roll + gulp per row path (motion v2 "dropbin"). epoch counts the
    // expanded sidebar's frames so only a change seen frame-to-frame plays.
    struct CountRoll {
        std::wstring last, prev;
        uint64_t start = 0;
        uint64_t epoch = 0;
        bool down = false;
    };
    std::unordered_map<std::wstring, CountRoll> counts;
    uint64_t count_epoch = 0;
    // Star flight (motion v2 "star"): launch point, start, and the 已加星标
    // row as last painted (valid when star_dest_epoch == count_epoch).
    D2D1_POINT_2F star_from{};
    uint64_t star_start = 0;
    bool star_landed = false;
    D2D1_RECT_F star_dest{};
    uint64_t star_dest_epoch = 0;
    uint64_t pin_lift_start = 0;
    uint64_t pin_last = 0;
    bool animations = true;
    uint64_t animations_checked = 0;
};

SidebarMotion& SidebarMotionFor(const void* renderer) {
    static std::unordered_map<const void*, SidebarMotion> motions;
    return motions[renderer];
}

// The pill spans both springs: leading edge from the stiff one, trailing edge
// from the soft one, cut to kPillMaxStretch rows and a touch thinner while
// stretched.
D2D1_RECT_F StretchPill(const D2D1_RECT_F& lead, const D2D1_RECT_F& trail, float scale) {
    D2D1_RECT_F pill = D2D1::RectF((std::min)(lead.left, trail.left), (std::min)(lead.top, trail.top),
                                   (std::max)(lead.right, trail.right), (std::max)(lead.bottom, trail.bottom));
    const float row_h = (std::max)(1.0f, lead.bottom - lead.top);
    const float max_h = row_h * kPillMaxStretch;
    if (pill.bottom - pill.top > max_h) {
        if (lead.top >= trail.top) pill.top = pill.bottom - max_h;  // moving down: the bottom leads
        else pill.bottom = pill.top + max_h;
    }
    const float stretch = (std::clamp)((pill.bottom - pill.top - row_h) / row_h, 0.0f, 1.0f);
    pill.left += 2.0f * scale * stretch;
    pill.right -= 2.0f * scale * stretch;
    return pill;
}

float ChevronAngle(SidebarMotion& m, const std::wstring& key, bool expanded, uint64_t now, bool& moving) {
    auto [it, fresh] = m.chevrons.try_emplace(key);
    ChevronTurn& turn = it->second;
    if (fresh) {
        turn.expanded = expanded;
        turn.at = 0;
    } else if (turn.expanded != expanded) {
        turn.expanded = expanded;
        turn.at = m.animations ? now : 0;
    }
    float p = 1.0f;
    if (turn.at) {
        const float t = static_cast<float>(now - turn.at);
        p = motion::SpringProgress(motion::spring::Snappy, t);
        if (t < static_cast<float>(motion::SpringSettleMs(motion::spring::Snappy))) moving = true;
        else turn.at = 0;
    }
    return 90.0f * (expanded ? p : 1.0f - p);
}

} // namespace

bool SidebarSelectionMovingForTest(const MainRenderer* renderer) {
    const auto& m = SidebarMotionFor(renderer);
    return m.lead.Active(motion::NowMs());
}
D2D1_RECT_F SidebarHoverPositionForTest(const MainRenderer* renderer) {
    return SidebarMotionFor(renderer).hover_rect;
}

D2D1_RECT_F MainRenderer::SidebarRect(float w, float h) const {
    float top = title_bar_height_ + (EmbeddedPickerLayout()
        ? (NavigationHeightDip() + embedded_picker_strip_dip_) * scale_
        : (FullWidthRows() ? toolbar_height_ : 0.0f) + gap_);
    float bottom = h - SidebarBottomChromeHeight() - gap_;
    const float width = SidebarPeekVisible(w) ? SidebarFullWidth(w) : SidebarOwnWidth(w);
    // 侧边栏位置 右侧: the same column mirrored onto the right edge.
    if (SidebarOnRight()) return D2D1::RectF(w - width, top, w, bottom);
    return D2D1::RectF(0.0f, top, width, bottom);
}

void MainRenderer::SidebarGroupBands(const WindowViewModel& vm, float w, float h,
                                     std::vector<SidebarGroupBand>& out) const {
    std::vector<SidebarSlot> slots;
    LayoutSidebar(vm, SidebarRect(w, h), scale_, slots, &out);
}

D2D1_RECT_F MainRenderer::StagingTrayRect(const WindowViewModel& vm, float w, float h) const {
    std::vector<SidebarSlot> slots;
    LayoutSidebar(vm, SidebarRect(w, h), scale_, slots);
    for (const auto& slot : slots) {
        if (slot.kind == SidebarSlot::TrayPanel) return slot.rc;
    }
    return D2D1::RectF();
}

int MainRenderer::TrayDeckCapacity(float window_w) const {
    // Card stack window: top card + two peeking layers + one hidden card
    // that keeps transitions continuous. Independent of the window width.
    (void)window_w;
    return 4;
}
// Hover peek: the expanded sidebar floats over the panes on a raised card.
void MainRenderer::DrawSidebarPeek(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                   const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    const D2D1_RECT_F sb = SidebarRect(rect.right, rect.bottom);
    // The card sits in the window's lower-left corner: it takes the window's
    // corner radius (Windows 11 rounds the frame at 8 DIP) instead of the
    // larger flyout radius, with an even gap to the left edge and the bottom.
    // Fixed rather than theme.radius_*: 更圆的角 enlarges those, the frame stays 8.
    constexpr float kWindowCornerDip = 8.0f;
    const float r = kWindowCornerDip * scale_;
    // The same gap the window keeps around its panes (间距); the card bottom
    // then meets the sidebar's own bottom, so no row paints past the card.
    const float gap = gap_;
    // The right edge is the sidebar's own: the overlay scrollbar (2 DIP in from
    // sb.right) then hugs the card edge, and clicks close the peek exactly
    // outside what is painted.
    // Mirrored for a right-side sidebar: the gap is on the window's right edge
    // and the card's inner (left) edge is the sidebar's own.
    const D2D1_RECT_F card = SidebarOnRight()
        ? D2D1::RectF(sb.left, sb.top - 2.0f * scale_, rect.right - gap, (std::max)(sb.bottom, sb.top))
        : D2D1::RectF(gap, sb.top - 2.0f * scale_, sb.right, (std::max)(sb.bottom, sb.top));
    // Soft Gaussian elevation, lighter than a menu: the card is wide and tall,
    // so the mockup's 40 px key shadow read as a heavy smudge along the list.
    const bool dark_ui = ThemeIsDark(theme);
    const bool glass_mode = glass_backdrop_active_ && !IsHighContrast();
    if (glass_mode) {
        const auto m = glass_luma_grid_.SampleZonePx(card, rect, vm.dark, GlassZoneId::SidebarCard, 0.34f, 0.68f);
        Theme peek_theme = MakeGlassZoneTheme(glass_base_theme_, m, true, GlassZoneRole::SidebarCard);
        if (!DrawInFrameFlyout(card, r, peek_theme))
            DrawGlassOverlayCard(dc, card, theme.radius_flyout, scale_, m, true, true);
        ApplyZoneSurface(peek_theme, true, m.recommended_veil_alpha);
        DrawSidebar(vm, rect, peek_theme);
        ApplyZoneSurface(theme, false, 0.0f);
        return;
    }
    if (glass_style_.Workspace()) {
        auto surface = theme;
        if (DrawInFrameFlyout(card, theme.radius_flyout * scale_, surface)) {
            DrawSidebar(vm, rect, surface);
            return;
        }
    }
    if (!IsHighContrast()) {
        DrawElevationShadow(dc, card, r, 9.0f * scale_, 4.0f * scale_,
                            dark_ui ? D2D1::ColorF(0x000000, 0.34f) : D2D1::ColorF(0x303B50, 0.10f));
        DrawElevationShadow(dc, card, r, 1.0f * scale_, 0.5f * scale_,
                            dark_ui ? D2D1::ColorF(0x000000, 0.28f) : D2D1::ColorF(0x303B50, 0.07f));
    }
    MakeBrush(dc, BlendOver(theme.surface_flyout, theme.bg), brFillSelected_);
    FillRoundedRect(dc, brFillSelected_.get(), card.left, card.top,
                    card.right - card.left, card.bottom - card.top, r);
    MakeBrush(dc, theme.stroke_card, brStrokeCard_);
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 0.5f, card.top + 0.5f,
        card.right - 0.5f, card.bottom - 0.5f), r, r), brStrokeCard_.get(), 1.0f);
    DrawSidebar(vm, rect, theme);
}

// Mockup .peek-zone::after: a 56 DIP accent bar on the left edge at 28%,
// 80 DIP at 60% while the pointer rests in the strip that opens the overlay.
void MainRenderer::DrawSidebarEdgeHint(const D2D1_RECT_F& rect, const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    const D2D1_RECT_F sb = SidebarRect(rect.right, rect.bottom);
    const float height = (sidebar_edge_hot_ ? 80.0f : 56.0f) * scale_;
    if (sb.bottom - sb.top < height) return;
    const float mid = (sb.top + sb.bottom) * 0.5f;
    D2D1_COLOR_F color = IsHighContrast() ? theme.text : theme.accent;
    color.a *= sidebar_edge_hot_ ? 0.6f : 0.28f;
    MakeBrush(dc, color, brFillHover_);
    // Inside the window's 4 DIP margin, so it never lands on the pane's border.
    const float x = SidebarOnRight() ? rect.right - 4.0f * scale_ : 1.0f * scale_;  // the sidebar's edge
    FillRoundedRect(dc, brFillHover_.get(), x, mid - height * 0.5f, 3.0f * scale_, height, 1.5f * scale_);
}

namespace {
// Motion v2 "rail": up to this collapse value the wide rows glide onto their
// rail cells; past it the wide paint crossfades into the rail paint in place.
constexpr float kRailGlideEnd = 0.7f;
}  // namespace

namespace {
// A row plate stays a rounded row, never a stadium, however round the theme
// (Painter::DrawSidebarItem caps the same way).
float SidebarRowCornerCap(const D2D1_RECT_F& rc) noexcept { return (rc.bottom - rc.top) * 0.375f; }

// 主题包 sidebar (concept v6): line icons from the command set instead of the
// colour Fluent pictures and shell icons, so the pane takes the pack's colours.
// 液态玻璃工作区同样用线条图标：彩色 Fluent 小图在玻璃上显得杂，线条图标随强调色，
// 与工具栏、菜单是同一套光学网格（command_icons）。
bool ThemedSidebarIcons(bool glass = false) noexcept {
    return !IsHighContrast() && (glass || ActiveThemePalette() != nullptr);
}

// The mockup's section shapes and colours (SECTIONS in the v6 concept).
command_icons::Icon SectionIcon(int id) noexcept {
    switch (id) {
    case 0: return command_icons::Icon::Workspace;
    case 1: return command_icons::Icon::Home;
    case 2: return command_icons::Icon::Search;
    case 3: return command_icons::Icon::Computer;
    case 4: return command_icons::Icon::Tag;
    case 5: return command_icons::Icon::Computer;
    case 6: return command_icons::Icon::Cloud;
    case 7: return command_icons::Icon::Star;
    case 30: return command_icons::Icon::TabStrip;  // 竖排标签 (app::kVerticalTabsSectionId)
    default: return command_icons::Icon::None;
    }
}

D2D1_COLOR_F SectionTone(int id, const Theme& theme) noexcept {
    switch (id) {
    case 7: return HexColor(0xE8A317);           // 收藏夹
    case 0: case 6: return HexColor(0x3D7FD9);   // 工作区, OneDrive
    case 30: return theme.accent;                // 标签页, as the concept's side tabs
    default: return HexColor(0x4F7AD8);
    }
}
}  // namespace

void MainRenderer::DrawThemedSidebarIcon(command_icons::Icon icon, const D2D1_RECT_F& rc,
                                         const D2D1_COLOR_F& ink, const Theme& theme) {
    auto* dc = compositor_ ? compositor_->Dc() : nullptr;
    if (!dc || icon == command_icons::Icon::None) return;
    MakeBrush(dc, ink, brThemedIcon_);
    // 液态玻璃：图标单色（不再一笔强调色），和画廊的线性图标一致。
    MakeBrush(dc, glass_style_.Workspace() && !IsHighContrast() ? ink : theme.accent, brThemedIconAccent_);
    command_icons::DrawTwoTone(dc, brThemedIcon_.get(), brThemedIconAccent_.get(), paneHeaderStroke_.get(), icon,
                               command_icons::CenteredBounds(rc, 16.0f * scale_), 1.0f,
                               command_icons::kStroke * scale_);
}

void MainRenderer::DrawSidebar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme) {
#if defined(PULSE_PICKER_INPROCESS_PROOF) || defined(PULSE_WITH_TEST_HOOKS)
    if (notify_hwnd_) for (const auto* key : {L"Pulse.SidebarThumb.Ready", L"Pulse.SidebarThumb.Pending",
            L"Pulse.SidebarThumb.Failed", L"Pulse.SidebarThumb.Checks", L"Pulse.SidebarThumb.Checked"})
        RemovePropW(notify_hwnd_, key);
#endif
    if (glass_style_.Workspace() && !SidebarPeekVisible(rect.right)) {
        const auto panel = SidebarRect(rect.right, rect.bottom);
        // SidebarRect already reserves the pane gaps. A second vertical inset
        // clips the rail's first and last lenses and misaligns the bottom edges.
        const float dx = std::min(4.0f * scale_, (panel.right - panel.left) * 0.065f);
        glass_style_.Draw(GlassPart::Sidebar, {panel.left + dx, panel.top, panel.right - dx, panel.bottom});
    }
    const bool folding = collapse_anim_ && rect.right / scale_ >= kSidebarRailWindowDip;
    if (!folding) {
        DrawSidebarPass(vm, rect, theme, false, 0.0f, 1.0f);
        return;
    }
    // The wide layout and the rail layout place icons differently (row
    // heights, section titles, drive tiles), so switching between them when
    // the animation settled made every icon jump. Instead the wide rows land
    // on the rail cells first and the rail fades in over them: the frame the
    // animation ends on is already the static rail (and expanding starts from it).
    const float v = std::clamp(collapse_value_, 0.0f, 1.0f);
    const float glide = (std::min)(1.0f, v / kRailGlideEnd);
    float mix = std::clamp((v - kRailGlideEnd) / (1.0f - kRailGlideEnd), 0.0f, 1.0f);
    mix = mix * mix * (3.0f - 2.0f * mix);
    if (mix < 1.0f) DrawSidebarPass(vm, rect, theme, false, glide, 1.0f - mix);
    if (mix > 0.0f) DrawSidebarPass(vm, rect, theme, true, 1.0f, mix);
}

void MainRenderer::DrawSidebarPass(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& in_theme,
                                   bool rail_pass, float glide, float opacity) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    D2D1_RECT_F sb = SidebarRect(rect.right, rect.bottom);
    const D2D1_RECT_F sb_clip = sb;
    // Collapse/expand: lay out at the expanded width and reveal it through
    // the easing width, so labels slide rather than re-wrap every frame. The
    // rail pass lays out at the rail width, exactly as the settled rail does.
    const bool folding = collapse_anim_ && rect.right / scale_ >= kSidebarRailWindowDip;
    // A right-hand sidebar folds into a rail at the window's right edge.
    if (folding && rail_pass && SidebarOnRight())
        sb.left = sb.right - kSidebarRailWidthDip * scale_;
    else if (folding && rail_pass)
        sb.right = sb.left + kSidebarRailWidthDip * scale_;
    else if (folding)
        sb.right = (std::max)(sb.right, sb.left + SidebarFullWidth(rect.right));
    const float w = sb.right - sb.left;

    // Partially visible scrolled rows must not paint over the toolbar or status bar.
    dc->PushAxisAlignedClip(sb_clip, D2D1_ANTIALIAS_MODE_ALIASED);
    // Motion v2 "rail": while the sidebar folds, the icon column stays solid
    // and everything right of it (labels, counts) fades - late on the way
    // out to full width, early on the way into the rail.
    bool label_layer = false;
    ComPtr<ID2D1LinearGradientBrush> fade;
    if (folding && !rail_pass) {
        const float open = std::clamp((1.0f - collapse_value_ - 0.35f) / 0.65f, 0.0f, 1.0f);
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, D2D1::ColorF(0, 0, 0, 1.0f)},
            {0.5f, D2D1::ColorF(0, 0, 0, 1.0f)},
            {1.0f, D2D1::ColorF(0, 0, 0, open * open)},
        };
        ComPtr<ID2D1GradientStopCollection> stop_set;
        const float x0 = sb.left + 38.0f * scale_;
        if (FAILED(dc->CreateGradientStopCollection(stops, 3, &stop_set)) || !stop_set.get() ||
            FAILED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(x0 - 8.0f * scale_, 0.0f),
                                                    D2D1::Point2F(x0 + 8.0f * scale_, 0.0f)),
                stop_set.get(), &fade)))
            fade.reset();
    }
    // The same layer carries the crossfade between the wide and rail passes.
    if (fade.get() || opacity < 0.999f) {
        D2D1_LAYER_PARAMETERS1 lp = D2D1::LayerParameters1(sb_clip, nullptr,
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(),
            std::clamp(opacity, 0.0f, 1.0f), fade.get());
        dc->PushLayer(lp, nullptr);
        label_layer = true;
    }

    // The sidebar sits on the shared sheet painted by Render(); the pane cards
    // beside it provide the edge, so it has no fill or divider of its own.

    std::vector<SidebarSlot> slots;
    PULSE_SIDEBAR_MARK("sidebar_layout_begin");
    SidebarFavoritesLayout favorites;
    LayoutSidebar(vm, sb, scale_, slots, nullptr, &favorites);
    PULSE_SIDEBAR_MARK("sidebar_layout_end");
    const bool compact = SidebarRailLayout(w, scale_);
    const bool glass_mode = painter_.GlassMode();
    Theme theme = in_theme;
    bool dark_ui = ThemeIsDark(theme);
    D2D1_COLOR_F accent_fg = glass_mode ? GlassAccentInk(theme.accent, dark_ui) : theme.accent;
    const float saved_glass_veil = painter_.GlassVeilAlpha();

    // Card-less docked sidebar sits directly on the ultra-clear L0 liquid glass
    // shell: sample 12 deterministic vertical bands (1:1 with the 16x16 luma grid
    // vertical resolution) so every section header, quick-access row, workspace
    // card, tag row, and badge matches the exact backdrop brightness behind it
    // with rock-steady temporal hysteresis while scrolling or moving.
    constexpr int kSidebarBands = SidebarGlassBandsCache::kBands;
    const bool per_band_glass = glass_mode && !IsHighContrast() && !SidebarPeekVisible(rect.right) &&
                                frame_rect_.right > frame_rect_.left && frame_rect_.bottom > frame_rect_.top &&
                                sb.bottom > sb.top + 8.0f;
    if (per_band_glass) {
        if (!sidebar_glass_bands_cache_) {
            sidebar_glass_bands_cache_ = std::make_unique<SidebarGlassBandsCache>();
        }
        auto& sb_cache = *sidebar_glass_bands_cache_;
        const uint64_t sb_key = GlassCacheHashRect(glass_zone_cache_ctx_.sig, sb);
        const bool cache_hit = sb_cache.valid && glass_zone_cache_ctx_.settled &&
            sb_cache.luma_gen == glass_zone_cache_ctx_.luma_gen &&
            sb_cache.tint_key == glass_zone_cache_ctx_.tint_key &&
            sb_cache.key == sb_key;
        if (!cache_hit) {
            const float band_h = (sb.bottom - sb.top) / static_cast<float>(kSidebarBands);
            for (int b = 0; b < kSidebarBands; ++b) {
                const D2D1_RECT_F brc = D2D1::RectF(
                    sb.left, sb.top + static_cast<float>(b) * band_h,
                    sb.right, sb.top + static_cast<float>(b + 1) * band_h);
                const auto bm = glass_luma_grid_.SampleZonePx(
                    brc, frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 16 + b);
                auto& bd = sb_cache.bands[static_cast<size_t>(b)];
                bd.theme = MakeGlassZoneTheme(glass_base_theme_, bm, true, GlassZoneRole::Chrome);
                bd.veil = bm.recommended_veil_alpha;
                bd.dark = bm.light_ink;
                bd.accent = GlassAccentInk(bd.theme.accent, bd.dark);
            }
            sb_cache.luma_gen = glass_zone_cache_ctx_.luma_gen;
            sb_cache.tint_key = glass_zone_cache_ctx_.tint_key;
            sb_cache.key = sb_key;
            sb_cache.valid = glass_luma_grid_.Valid() && !glass_luma_grid_.HasUnconvergedPolarity();
        }
    }
    int active_band = -1;
    auto apply_band = [&](const D2D1_RECT_F& item_rc) {
        if (!per_band_glass || !sidebar_glass_bands_cache_) return;
        const float cy = (item_rc.top + item_rc.bottom) * 0.5f;
        const float t = std::clamp((cy - sb.top) / (std::max)(1.0f, sb.bottom - sb.top), 0.0f, 0.9999f);
        const int b = std::clamp(static_cast<int>(t * static_cast<float>(kSidebarBands)), 0, kSidebarBands - 1);
        if (b == active_band) return;
        active_band = b;
        const auto& bd = sidebar_glass_bands_cache_->bands[static_cast<size_t>(b)];
        theme = bd.theme;
        dark_ui = bd.dark;
        accent_fg = bd.accent;
        ApplyZoneSurface(theme, true, bd.veil);
    };
    struct SidebarBandRestore {
        MainRenderer* self;
        const Theme* base;
        float veil;
        bool active;
        ~SidebarBandRestore() {
            if (active) self->ApplyZoneSurface(*base, true, veil);
        }
    } sidebar_band_restore{this, &in_theme, saved_glass_veil, glass_mode};

    // Painter borrows its theme. Keep it on the caller-owned palette for a
    // solid sidebar; any temporary glass palette is restored before return.
    painter_.BeginFrame(glass_mode ? theme : in_theme, IsHighContrast());
    // The scrolled rows end above the tray's gap: a row half past the edge is
    // cut there (as at the top), the tray itself drawn outside this clip.
    float content_bottom = 0.0f;
    for (const auto& slot : slots)
        if (slot.content_bottom > 0.0f) { content_bottom = slot.content_bottom; break; }
    const bool content_clip = !compact && !folding && content_bottom > sb_clip.top && content_bottom < sb_clip.bottom;
    const D2D1_RECT_F content_rc = D2D1::RectF(sb_clip.left, sb_clip.top, sb_clip.right, content_bottom);
    // A row cut by that edge fades out over the last 32 DIP (约一行高，半截字不再突兀), so it reads as
    // going on under the tray rather than a box clipped flush against its card.
    ComPtr<ID2D1LinearGradientBrush> content_fade;
    bool content_cut = false;
    if (content_clip)
        for (const auto& slot : slots)
            if (slot.kind != SidebarSlot::TrayPanel && slot.rc.top < content_bottom && slot.rc.bottom > content_bottom + 0.5f) {
                content_cut = true;
                break;
            }
    if (content_cut) {
        const D2D1_GRADIENT_STOP stops[] = {{0.0f, D2D1::ColorF(0, 0, 0, 1.0f)}, {1.0f, D2D1::ColorF(0, 0, 0, 0.0f)}};
        ComPtr<ID2D1GradientStopCollection> stop_set;
        if (FAILED(dc->CreateGradientStopCollection(stops, 2, &stop_set)) || !stop_set.get() ||
            FAILED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, content_bottom - 32.0f * scale_),
                                                    D2D1::Point2F(0.0f, content_bottom)),
                stop_set.get(), &content_fade)))
            content_fade.reset();
    }
    const auto push_content = [&] {
        if (!content_clip) return;
        dc->PushAxisAlignedClip(content_rc, D2D1_ANTIALIAS_MODE_ALIASED);
        if (content_fade.get())
            dc->PushLayer(D2D1::LayerParameters1(content_rc, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                 D2D1::IdentityMatrix(), 1.0f, content_fade.get()),
                          nullptr);
    };
    const auto pop_content = [&] {
        if (!content_clip) return;
        if (content_fade.get()) dc->PopLayer();
        dc->PopAxisAlignedClip();
    };
    push_content();
    if (folding && !rail_pass && !compact && glide > 0.0f) {
        // Each row (and section title) glides toward the rail cell it becomes:
        // its icon centre meets the rail icon centre by the end of the glide.
        D2D1_RECT_F rail_sb = sb_clip;
        if (SidebarOnRight()) rail_sb.left = rail_sb.right - kSidebarRailWidthDip * scale_;
        else rail_sb.right = rail_sb.left + kSidebarRailWidthDip * scale_;
        std::vector<SidebarSlot> rail;
        LayoutSidebar(vm, rail_sb, scale_, rail);
        const auto is_row = [](const SidebarSlot& slot) {
            return slot.kind == SidebarSlot::Item || slot.kind == SidebarSlot::Drive ||
                   slot.kind == SidebarSlot::Tag;
        };
        for (auto& slot : slots) {
            const bool header = slot.kind == SidebarSlot::Header;
            if (slot.group < 0 || !(header || (is_row(slot) && slot.item >= 0))) continue;
            const SidebarSlot* cell = nullptr;
            for (const auto& r : rail) {
                if (r.group != slot.group) continue;
                const bool match = header ? (r.kind == SidebarSlot::Rail && r.item < 0 && r.sub == 0)
                                          : (is_row(r) && r.item == slot.item);
                if (match) { cell = &r; break; }
            }
            if (!cell) continue;  // not on the rail: the crossfade takes it out
            D2D1_POINT_2F from = D2D1::Point2F(slot.rc.left + 18.0f * scale_,
                                               (slot.rc.top + slot.rc.bottom) * 0.5f);
            if (slot.kind == SidebarSlot::Drive) {
                const D2D1_RECT_F icon = painter_.DriveSidebarItemIconRect(slot.rc);
                from = D2D1::Point2F((icon.left + icon.right) * 0.5f, (icon.top + icon.bottom) * 0.5f);
            }
            const float dx = header ? 0.0f : ((cell->rc.left + cell->rc.right) * 0.5f - from.x) * glide;
            const float dy = ((cell->rc.top + cell->rc.bottom) * 0.5f - from.y) * glide;
            slot.rc = D2D1::RectF(slot.rc.left + dx, slot.rc.top + dy, slot.rc.right + dx, slot.rc.bottom + dy);
            if (slot.clip.bottom > slot.clip.top)
                slot.clip = D2D1::RectF(slot.clip.left + dx, slot.clip.top + dy,
                                        slot.clip.right + dx, slot.clip.bottom + dy);
        }
    }

    // Only the most specific matching row is selected (Desktop, not also the
    // C: drive that contains it). That row owns one pill that glides to the
    // newly selected row (ui_motion.h); reorder gestures and high contrast
    // keep the static fill.
    int selected_slot = -1;
    {
        size_t best = 0;
        for (size_t k = 0; k < slots.size(); ++k) {
            const auto& slot = slots[k];
            if (slot.kind != SidebarSlot::Item && slot.kind != SidebarSlot::Drive &&
                slot.kind != SidebarSlot::Tag) continue;
            if (slot.group < 0 || slot.item < 0) continue;
            const auto& item = vm.sidebar[slot.group].items[slot.item];
            if (item.tab_row) continue;  // tabs mark themselves (active card)
            if (!PathIsSelfOrChild(item.path, vm.pane.path)) continue;
            if (selected_slot < 0 || item.path.size() > best) {
                selected_slot = static_cast<int>(k);
                best = item.path.size();
            }
        }
    }
    const bool reordering = vm.sidebar_pin_drag_index >= 0 || vm.sidebar_group_drag_id >= 0;
    const int pill_slot = !reordering && !IsHighContrast() && selected_slot >= 0 &&
        slots[static_cast<size_t>(selected_slot)].clip.bottom <= slots[static_cast<size_t>(selected_slot)].clip.top
        ? selected_slot : -1;
    SidebarMotion& sm = SidebarMotionFor(this);
    if (motion_now_ - sm.animations_checked > 2000 || !sm.animations_checked) {
        // The Windows animation switch, re-read every couple of seconds.
        sm.animations_checked = motion_now_ ? motion_now_ : 1;
        sm.animations = motion::SystemAnimationsEnabled();
        sm.lead.SetAnimationsEnabled(sm.animations);
        sm.hover.SetAnimationsEnabled(sm.animations);
    }
    bool sidebar_moving = false;
    // One hover plate glides between rows (the menus' plate); reorders and
    // high contrast keep each row's own static hover.
    const bool plate_live = !reordering && !IsHighContrast();
    int hover_slot = -1;
    if (plate_live) {
        for (size_t k = 0; k < slots.size(); ++k) {
            const auto& slot = slots[k];
            if (slot.kind != SidebarSlot::Item && slot.kind != SidebarSlot::Drive &&
                slot.kind != SidebarSlot::Tag) continue;
            if (slot.group < 0 || slot.item < 0) continue;
            if (slot.clip.bottom > slot.clip.top) continue;
            if (static_cast<int>(k) == pill_slot) continue;
            const auto& item = vm.sidebar[slot.group].items[slot.item];
            if (item.tab_row && item.tab_active) continue;  // the raised card is its own hover
            if (IsHovered(vm, HitTestResult::SidebarItem, slot.run) ||
                IsHovered(vm, HitTestResult::SidebarItemAction, slot.run) ||
                IsHovered(vm, HitTestResult::SidebarItemExpand, slot.run)) {
                hover_slot = static_cast<int>(k);
                break;
            }
        }
    }
    if (!rail_pass) {  // the fold's rail pass leaves the hover plate to the wide pass
        const uint64_t context = compact ? 1u : 2u;
        const float dt = static_cast<float>((std::min<uint64_t>)(motion_now_ - sm.hover_last, 64));
        sm.hover_last = motion_now_;
        if (hover_slot >= 0) {
            const auto& slot = slots[static_cast<size_t>(hover_slot)];
            // Coming from nothing, the plate appears at the row (no glide
            // from wherever it was last).
            if (sm.hover_alpha <= 0.0f) {
                ++sm.hover_context;
                sm.hover_liquid.Reset();
            }
            sm.hover_key = slot.run;
            sm.hover_target = slot.rc;
            sm.hover_rect = sm.hover_liquid.Shape(
                sm.hover.Update(context * 0x10000u + sm.hover_context, slot.run, slot.rc,
                                motion_frame_, motion_now_, motion::spring::Plate),
                dt, sm.animations);
            sm.hover_radius = (std::min)((compact ? theme.radius_control : theme.radius_flyout) * scale_,
                                         SidebarRowCornerCap(slot.rc));
            sm.hover_alpha = sm.animations ? (std::min)(1.0f, sm.hover_alpha + dt / kHoverFadeInMs) : 1.0f;
        } else {
            // Fading out where it was; kept in step so a pointer coming back
            // mid-fade glides on from there.
            sm.hover_alpha = sm.animations && plate_live ? (std::max)(0.0f, sm.hover_alpha - dt / kHoverFadeOutMs) : 0.0f;
            if (sm.hover_alpha > 0.0f)
                sm.hover_rect = sm.hover_liquid.Shape(
                    sm.hover.Update(context * 0x10000u + sm.hover_context, sm.hover_key, sm.hover_target,
                                    motion_frame_, motion_now_, motion::spring::Plate),
                    dt, sm.animations && plate_live);
            else {
                sm.hover.Hide();
                sm.hover_liquid.Reset();
            }
        }
        if (sm.hover.Active(motion_now_) || (sm.hover_alpha > 0.0f && sm.hover_alpha < 1.0f) ||
            sm.hover_liquid.Moving()) sidebar_moving = true;
    }
    const auto isSelectedSlot = [&](const SidebarSlot& slot) {
        if (slot.group >= 0 && slot.item >= 0) {
            const auto& entry = vm.sidebar[slot.group].items[slot.item];
            if (entry.selected_override) return true;
            if (entry.workspace_index >= 0) return entry.workspace_active;
        }
        return selected_slot >= 0 && &slot == &slots[static_cast<size_t>(selected_slot)];
    };
    // Picker tray group drop-highlight (shake/drag armed): dashed accent frame around the group.
    for (int g = 0; g < static_cast<int>(vm.sidebar.size()); ++g) {
        if (!vm.sidebar[static_cast<size_t>(g)].drop_highlight) continue;
        float top = 1e9f, bottom = -1.0f, left = 1e9f, right = -1.0f;
        for (const auto& slot : slots) {
            if (slot.group != g) continue;
            top = (std::min)(top, slot.rc.top);
            bottom = (std::max)(bottom, slot.rc.bottom);
            left = (std::min)(left, slot.rc.left);
            right = (std::max)(right, slot.rc.right);
        }
        if (bottom < 0.0f) continue;
        const float pad = 2.0f * scale_;
        const D2D1_RECT_F box = D2D1::RectF((std::max)(sb.left + 2.0f * scale_, left - pad),
            top - pad, (std::min)(sb.right - 2.0f * scale_, right + pad), bottom + pad);
        apply_band(box);
        const float r = theme.radius_flyout * scale_;
        MakeBrush(dc, WithAlpha(theme.accent, dark_ui ? 0.14f : 0.08f), brFillHover_);
        FillRoundedRect(dc, brFillHover_.get(), box.left, box.top,
                        box.right - box.left, box.bottom - box.top, r);
        ComPtr<ID2D1StrokeStyle> dash;
        ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        if (factory.get()) {
            D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties();
            props.dashStyle = D2D1_DASH_STYLE_DASH;
            factory->CreateStrokeStyle(props, nullptr, 0, &dash);
        }
        MakeBrush(dc, theme.accent, brAccent_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(box, r, r), brAccent_.get(), (std::max)(1.5f, 1.5f * scale_), dash.get());
    }
    // Vertical tabs: the block sits in a recessed well so open tabs read as
    // their own thing, apart from the places below; the active tab's card
    // rises out of it.
    for (int g = 0; g < static_cast<int>(vm.sidebar.size()); ++g) {
        if (!vm.sidebar[static_cast<size_t>(g)].tabs_section) continue;
        float top = 1e9f, bottom = -1.0f, left = 1e9f, right = -1.0f;
        for (const auto& slot : slots) {
            if (slot.group != g) continue;
            top = (std::min)(top, slot.rc.top);
            bottom = (std::max)(bottom, slot.rc.bottom);
            left = (std::min)(left, slot.rc.left);
            right = (std::max)(right, slot.rc.right);
        }
        if (bottom < 0.0f) break;
        const float pad = (compact ? 2.0f : 4.0f) * scale_;
        const D2D1_RECT_F well = D2D1::RectF((std::max)(sb.left + 2.0f * scale_, left - pad),
            top - pad, (std::min)(sb.right - 2.0f * scale_, right + pad), bottom + pad);
        apply_band(well);
        const float r = theme.radius_flyout * scale_;
        MakeBrush(dc, dark_ui ? D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 0.045f}
                              : D2D1_COLOR_F{0.0f, 0.0f, 0.0f, 0.035f}, brFillHover_);
        FillRoundedRect(dc, brFillHover_.get(), well.left, well.top,
                        well.right - well.left, well.bottom - well.top, r);
        MakeBrush(dc, dark_ui ? D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 0.06f}
                              : D2D1_COLOR_F{0.0f, 0.0f, 0.0f, 0.05f}, brStrokeDivider_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(well.left + 0.5f, well.top + 0.5f,
            well.right - 0.5f, well.bottom - 0.5f), r, r), brStrokeDivider_.get(), 1.0f);
        break;
    }
    if (!rail_pass && sm.hover_alpha > 0.0f) {
        apply_band(sm.hover_rect);
        D2D1_COLOR_F fill = theme.fill_hover;
        fill.a *= sm.hover_alpha;
        if (!glass_style_.Draw(GlassPart::Hover, sm.hover_rect, true, sm.hover_alpha))
            painter_.FillRoundedRect(sm.hover_rect, sm.hover_radius, fill);
    }
    if (pill_slot >= 0) {
        const auto& slot = slots[static_cast<size_t>(pill_slot)];
        const auto& item = vm.sidebar[slot.group].items[slot.item];
        const uint64_t context = compact ? 1u : 2u;
        const int64_t key = static_cast<int64_t>(std::hash<std::wstring>{}(item.path)) ^
                            (static_cast<int64_t>(slot.group) << 48);
        const D2D1_RECT_F lead = sm.lead.Update(context, key, slot.rc, motion_frame_, motion_now_, kPillLead);
        // One continuously retargeted spring keeps the transition without a second
        // stretching tail competing with hover during rapid tab changes.
        const D2D1_RECT_F trail = lead;
        const D2D1_RECT_F pill = StretchPill(lead, trail, scale_);
        if (sm.lead.Active(motion_now_)) sidebar_moving = true;
        apply_band(pill);
        const float radius = (std::min)((compact ? theme.radius_control : theme.radius_flyout) * scale_,
                                        SidebarRowCornerCap(slot.rc));
        // Same fills the static rows use (Painter::DrawSidebarItem / rail).
        D2D1_COLOR_F fill = theme.fill_selected;
        if (!compact && !glass_mode) {
            fill = dark_ui ? D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 26.0f / 255.0f}
                           : D2D1_COLOR_F{0.0f, 0.0f, 0.0f, 20.0f / 255.0f};
        }
        const bool glass_pill = glass_style_.Draw(GlassPart::Selected, pill);
        if (!glass_pill) {
            MakeBrush(dc, fill, brFillSelected_);
            FillRoundedRect(dc, brFillSelected_.get(), pill.left, pill.top,
                            pill.right - pill.left, pill.bottom - pill.top, radius);
            if (glass_mode && !compact) {
                painter_.StrokeRoundedRect(pill, radius, WithAlpha(accent_fg, dark_ui ? 0.30f : 0.24f), 1.0f);
                DrawGlassCapsuleSpecularRim(dc, pill, radius, scale_, dark_ui, false);
            }
        }
        if (glass_pill && !compact) {
            // NavigationView: the accent drop rides the pill's left edge and
            // leans toward the row while the pill is still gliding.
            const float lead_px = (slot.rc.top + slot.rc.bottom - pill.top - pill.bottom) * 0.5f;
            DrawNavSelectionDrop(dc, pill, lead_px, theme.accent, dark_ui, scale_, 4.0f, 3.5f);
        }
        if (compact) {
            // Rail: an accent bar at the pill's left edge marks the current place.
            const float bar_h = (std::min)(16.0f * scale_, pill.bottom - pill.top - 8.0f * scale_);
            const float bar_y = (pill.top + pill.bottom - bar_h) * 0.5f;
            MakeBrush(dc, theme.accent, brAccent_);
            FillRoundedRect(dc, brAccent_.get(), pill.left, bar_y, 3.0f * scale_, bar_h, 1.5f * scale_);
        }
    }
    if (pill_slot < 0) {
        sm.lead.Hide();
    }
    const auto isPillSlot = [&](const SidebarSlot& slot) {
        return pill_slot >= 0 && &slot == &slots[static_cast<size_t>(pill_slot)];
    };
    // Every return below asks for the next frame while something moves.
    struct FrameRequest {
        const MainRenderer* self;
        const bool& moving;
        ~FrameRequest() {
            if (moving) self->RequestMotionFrame();
        }
    } frame_request{this, sidebar_moving};

    if (compact) {
        // Rail rows that read as text instead of lookalike icons: drive letters
        // over a capacity bar, workspace initials in the workspace's color, and
        // a "+" tile where an empty workspace section would leave a blank cell.
        const auto draw_rail_tile = [&](const SidebarSlot& slot, const SidebarItem& item) -> bool {
            const float cx = (slot.rc.left + slot.rc.right) * 0.5f;
            const float cy = (slot.rc.top + slot.rc.bottom) * 0.5f;
            const auto centered = [&](float w, float h) {
                return D2D1::RectF(std::round(cx - w * 0.5f), std::round(cy - h * 0.5f),
                                   std::round(cx - w * 0.5f) + w, std::round(cy - h * 0.5f) + h);
            };
            if (item.workspace_empty) {
                // Same action as the wide card's button: save the current layout.
                if (IsHovered(vm, HitTestResult::SidebarWorkspaceAction, slot.run, 4))
                    painter_.FillRoundedRect(slot.rc, theme.radius_control * scale_, theme.fill_hover);
                const float t = 24.0f * scale_;
                const D2D1_RECT_F tile = centered(t, t);
                painter_.StrokeRoundedRect(tile, 7.0f * scale_, theme.text_secondary, 1.0f * scale_);
                DrawIconText(tile.left, tile.top, t, t, kIconAdd, L"+", theme.text_secondary, 0.72f);
                return true;
            }
            if (IsHighContrast()) return false;
            if (item.workspace_index >= 0 && !item.label.empty()) {
                const float t = 24.0f * scale_;
                const D2D1_RECT_F tile = centered(t, t);
                const D2D1_COLOR_F fill = item.icon_color.a > 0.0f ? item.icon_color : theme.accent;
                painter_.FillRoundedRect(tile, 7.0f * scale_, fill);
                std::wstring initial = item.label.substr(0, IS_HIGH_SURROGATE(item.label[0]) ? 2 : 1);
                if (initial[0] >= L'a' && initial[0] <= L'z') initial[0] = static_cast<wchar_t>(initial[0] - L'a' + L'A');
                const float luma = 0.299f * fill.r + 0.587f * fill.g + 0.114f * fill.b;
                painter_.DrawText(initial, tile, compositor_->TextFormat(),
                                  luma > 0.62f ? HexColor(0x1F2421) : HexColor(0xFFFFFF),
                                  fluent::HorizontalAlignment::Center, fill);
                const int panes = static_cast<int>(item.workspace_panes.size());
                if (panes > 1) {
                    // How many panes the workspace opens, on a chip at the corner.
                    const float d = 12.0f * scale_;
                    const D2D1_RECT_F chip = D2D1::RectF(tile.right - d * 0.55f, tile.bottom - d * 0.6f,
                                                         tile.right + d * 0.45f, tile.bottom + d * 0.4f);
                    painter_.FillRoundedRect(chip, d * 0.5f, theme.surface_sheet);
                    painter_.StrokeRoundedRect(chip, d * 0.5f, theme.stroke_divider);
                    const wchar_t num[2] = {static_cast<wchar_t>(L'0' + (std::min)(panes, 9)), 0};
                    painter_.DrawText(num, chip, compositor_->SmallFormat(), theme.text_secondary,
                                      fluent::HorizontalAlignment::Center, theme.surface_sheet);
                }
                return true;
            }
            // Sidebar paths carry the extended prefix (\\?\C:\, \\?\UNC\server\share).
            std::wstring_view bare = item.path;
            const bool unc = bare.starts_with(L"\\\\?\\UNC\\") || (bare.starts_with(L"\\\\") && !bare.starts_with(L"\\\\?\\"));
            if (bare.starts_with(L"\\\\?\\") && !unc) bare.remove_prefix(4);
            if (item.is_drive && bare.size() >= 2 && bare[1] == L':') {
                const D2D1_RECT_F tile = centered(30.0f * scale_, 23.0f * scale_);
                const D2D1_COLOR_F fill = dark_ui ? D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 0.09f}
                                                  : D2D1_COLOR_F{0.0f, 0.0f, 0.0f, 0.065f};
                painter_.FillRoundedRect(tile, 5.0f * scale_, fill);
                wchar_t letter = bare[0];
                if (letter >= L'a' && letter <= L'z') letter = static_cast<wchar_t>(letter - L'a' + L'A');
                const wchar_t text[2] = {letter, 0};
                painter_.DrawText(text, D2D1::RectF(tile.left, tile.top, tile.right, tile.bottom - 4.0f * scale_),
                                  compositor_->TextFormat(), theme.text, fluent::HorizontalAlignment::Center);
                if (item.total_bytes > 0) {
                    // Used space, red once the drive is critically full.
                    const D2D1_RECT_F track = D2D1::RectF(tile.left + 4.0f * scale_, tile.bottom - 6.0f * scale_,
                                                          tile.right - 4.0f * scale_, tile.bottom - 3.0f * scale_);
                    painter_.FillRoundedRect(track, 1.5f * scale_,
                        dark_ui ? D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 0.16f} : D2D1_COLOR_F{0.0f, 0.0f, 0.0f, 0.13f});
                    const float ratio = std::clamp(item.used_ratio, 0.0f, 1.0f);
                    if (ratio > 0.0f) {
                        D2D1_RECT_F used = track;
                        used.right = (std::max)(track.left + 3.0f * scale_,
                                                track.left + (track.right - track.left) * ratio);
                        painter_.FillRoundedRect(used, 1.5f * scale_, item.danger ? theme.danger : theme.accent);
                    }
                }
                static const wchar_t system_drive = [] {
                    wchar_t dir[MAX_PATH]{};
                    const UINT n = GetSystemWindowsDirectoryW(dir, MAX_PATH);
                    wchar_t c = n >= 2 && dir[1] == L':' ? dir[0] : L'\0';
                    if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
                    return c;
                }();
                if (letter == system_drive) {
                    // The Windows drive carries a small four-pane mark.
                    const float q = 2.0f * scale_;
                    const float gap = 0.6f * scale_;
                    const float x0 = tile.left + 3.0f * scale_;
                    const float y0 = tile.top + 3.0f * scale_;
                    MakeBrush(dc, theme.accent, brAccent_);
                    for (int k = 0; k < 4; ++k) {
                        const float x = x0 + (k % 2) * (q + gap);
                        const float y = y0 + (k / 2) * (q + gap);
                        dc->FillRectangle(D2D1::RectF(x, y, x + q, y + q), brAccent_.get());
                    }
                }
                return true;
            }
            if (slot.group >= 0 && vm.sidebar[slot.group].add_action == SidebarAddAction::AddNetwork &&
                unc && !item.label.empty()) {
                // Network locations: an outlined tile with a short name, apart
                // from the filled drive tiles and from the section's globe.
                std::wstring abbr;
                for (const wchar_t c : item.label) {
                    if (c < 0x80) {
                        if (!iswalnum(c)) { if (!abbr.empty()) break; continue; }
                        abbr.push_back(c >= L'a' && c <= L'z' ? static_cast<wchar_t>(c - L'a' + L'A') : c);
                        if (abbr.size() >= 3) break;
                    } else {
                        if (!abbr.empty() || IS_HIGH_SURROGATE(c)) break;
                        abbr.push_back(c);
                        break;
                    }
                }
                if (abbr.empty()) abbr = item.label.substr(0, IS_HIGH_SURROGATE(item.label[0]) ? 2 : 1);
                const D2D1_RECT_F tile = centered(30.0f * scale_, 23.0f * scale_);
                const D2D1_COLOR_F ink = HexColor(dark_ui ? 0x6AA8F0 : 0x2F74C9);
                painter_.StrokeRoundedRect(D2D1::RectF(tile.left + 0.5f, tile.top + 0.5f, tile.right - 0.5f, tile.bottom - 0.5f),
                                           5.0f * scale_, ink, 1.3f * scale_);
                painter_.DrawText(abbr, tile, compositor_->SmallFormat(), ink, fluent::HorizontalAlignment::Center);
                if (item.status_dot) {
                    const float r = 3.0f * scale_;
                    MakeBrush(dc, theme.surface_sheet, brFillHover_);
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tile.right - 1.0f * scale_, tile.top + 1.0f * scale_),
                                                  r + 1.5f * scale_, r + 1.5f * scale_), brFillHover_.get());
                    MakeBrush(dc, item.status_color, brFillHover_);
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tile.right - 1.0f * scale_, tile.top + 1.0f * scale_), r, r),
                                    brFillHover_.get());
                }
                return true;
            }
            return false;
        };
        for (const auto& slot : slots) {
            apply_band(slot.rc);
            if (slot.kind == SidebarSlot::TrayPanel) {
                if (vm.tray_drop || !glass_style_.Draw(GlassPart::Shelf, slot.rc)) {
                    MakeBrush(dc, vm.tray_drop ? theme.fill_selected : theme.surface_flyout, brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), slot.rc.left, slot.rc.top,
                        slot.rc.right - slot.rc.left, slot.rc.bottom - slot.rc.top,
                        theme.radius_control * scale_);
                }
                DrawIconText(slot.rc.left, slot.rc.top, slot.rc.right - slot.rc.left,
                    slot.rc.bottom - slot.rc.top, kIconTray, L"Tray", theme.accent, 0.9f);
                if (vm.tray_deck.total_count > 0 && glass_style_.Active() && !IsHighContrast()) {
                    // Liquid glass: a count bead with a bright ring, like the
                    // gallery's notification dots, not a bare ink blob.
                    const float d = 16.0f * scale_;
                    const D2D1_POINT_2F c = D2D1::Point2F(slot.rc.right - 7.0f * scale_, slot.rc.top + 8.0f * scale_);
                    const bool dark_ink = theme.bg.r + theme.bg.g + theme.bg.b < 1.5f;
                    MakeBrush(dc, dark_ink ? D2D1::ColorF(0x0B1220, 0.92f) : D2D1::ColorF(0xFFFFFF, 0.96f), brFillHover_);
                    dc->FillEllipse(D2D1::Ellipse(c, d * 0.5f + 1.5f * scale_, d * 0.5f + 1.5f * scale_), brFillHover_.get());
                    MakeBrush(dc, theme.accent, brAccent_);
                    dc->FillEllipse(D2D1::Ellipse(c, d * 0.5f, d * 0.5f), brAccent_.get());
                    const size_t n = vm.tray_deck.total_count;
                    const std::wstring num = n > 9 ? L"9+" : std::to_wstring(n);
                    IDWriteTextFormat* fmt = compositor_ ? compositor_->SmallFormat() : nullptr;
                    if (fmt) {
                        const D2D1_RECT_F b = D2D1::RectF(c.x - d * 0.5f, c.y - d * 0.5f, c.x + d * 0.5f, c.y + d * 0.5f);
                        const DWRITE_TEXT_ALIGNMENT oldAlign = fmt->GetTextAlignment();
                        const DWRITE_PARAGRAPH_ALIGNMENT oldPara = fmt->GetParagraphAlignment();
                        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        const float al = 0.299f * theme.accent.r + 0.587f * theme.accent.g + 0.114f * theme.accent.b;
                        MakeBrush(dc, al < 0.6f ? D2D1::ColorF(0xFFFFFF, 1.0f) : D2D1::ColorF(0x0B1220, 1.0f), brText_);
                        if (!DrawAutoTextLayout(compositor_, fmt, brText_.get(), num.c_str(), b, D2D1_DRAW_TEXT_OPTIONS_NONE))
                            dc->DrawText(num.c_str(), static_cast<UINT32>(num.size()), fmt, b, brText_.get(),
                                         D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
                        fmt->SetTextAlignment(oldAlign);
                        fmt->SetParagraphAlignment(oldPara);
                    }
                } else if (vm.tray_deck.total_count > 0) {
                    const float badge = 14.0f * scale_;
                    MakeBrush(dc, theme.accent, brAccent_);
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(slot.rc.right - 6.0f * scale_,
                        slot.rc.top + 7.0f * scale_), badge * 0.5f, badge * 0.5f), brAccent_.get());
                }
                continue;
            }
            if (slot.kind == SidebarSlot::Rail) {
                const auto& group = vm.sidebar[slot.group];
                bool tag_section = false;
                for (const auto& it : group.items) {
                    if (it.is_tag) { tag_section = true; break; }
                }
                // sub 0 is the section's short title, sub 1 the icon row that
                // stands in for a folded section; each lights on its own (hit
                // sub_index 0 / 2) and both fold or unfold the section.
                if (IsHovered(vm, HitTestResult::SidebarHeader, slot.group, slot.sub == 1 ? 2 : 0)) {
                    MakeBrush(dc, theme.fill_hover, brFillSelected_);
                    FillRoundedRect(dc, brFillSelected_.get(), slot.rc.left, slot.rc.top,
                        slot.rc.right - slot.rc.left, slot.rc.bottom - slot.rc.top,
                        theme.radius_control * scale_);
                }
                if (slot.sub == 0) {
                    // A divider above the title (not at the very top) marks where
                    // the section starts, so the rail reads as groups.
                    if (slot.rc.top > sb.top + 1.0f) {
                        MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
                        FillRect(dc, brStrokeDivider_.get(), slot.rc.left + 6.0f * scale_,
                                 std::round(slot.rc.top - 2.0f * scale_),
                                 slot.rc.right - slot.rc.left - 12.0f * scale_, 1.0f);
                    }
                    const std::wstring& title = group.rail_header.empty() ? group.header : group.rail_header;
                    IDWriteTextFormat* title_fmt = compositor_->SmallFormat();
                    const bool title_hot = IsHovered(vm, HitTestResult::SidebarHeader, slot.group, 0);
                    // A chevron after the title says the row folds: it points
                    // right while folded and shows on hover while open.
                    const float chev = 7.0f * scale_;
                    const float chev_gap = 2.0f * scale_;
                    const float text_w = title_fmt && compositor_->DwriteFactory()
                        ? MeasureTextWidth(compositor_->DwriteFactory(), title_fmt, title) : 0.0f;
                    const float slot_w = slot.rc.right - slot.rc.left;
                    const bool show_chev = (group.collapsed || title_hot) && text_w > 0.0f &&
                                           text_w + chev_gap + chev <= slot_w - 2.0f * scale_;
                    if (!show_chev) {
                        painter_.DrawText(title, slot.rc, title_fmt, theme.text_secondary,
                                          fluent::HorizontalAlignment::Center);
                        continue;
                    }
                    const float x0 = std::round((slot.rc.left + slot.rc.right - (text_w + chev_gap + chev)) * 0.5f);
                    painter_.DrawText(title, D2D1::RectF(x0, slot.rc.top, x0 + text_w + 1.0f, slot.rc.bottom),
                                      title_fmt, theme.text_secondary, fluent::HorizontalAlignment::Left);
                    const float ccx = x0 + text_w + chev_gap + chev * 0.5f;
                    const float ccy = (slot.rc.top + slot.rc.bottom) * 0.5f;
                    const float arm = chev * 0.32f;
                    MakeBrush(dc, theme.text_secondary, brText_);
                    if (group.collapsed) {
                        dc->DrawLine(D2D1::Point2F(ccx - arm * 0.5f, ccy - arm), D2D1::Point2F(ccx + arm * 0.5f, ccy),
                                     brText_.get(), 1.2f * scale_);
                        dc->DrawLine(D2D1::Point2F(ccx + arm * 0.5f, ccy), D2D1::Point2F(ccx - arm * 0.5f, ccy + arm),
                                     brText_.get(), 1.2f * scale_);
                    } else {
                        dc->DrawLine(D2D1::Point2F(ccx - arm, ccy - arm * 0.5f), D2D1::Point2F(ccx, ccy + arm * 0.5f),
                                     brText_.get(), 1.2f * scale_);
                        dc->DrawLine(D2D1::Point2F(ccx, ccy + arm * 0.5f), D2D1::Point2F(ccx + arm, ccy - arm * 0.5f),
                                     brText_.get(), 1.2f * scale_);
                    }
                    continue;
                }
                if (tag_section && !IsHighContrast()) {
                    // Folded tags: the first tag colors in a small cluster (up
                    // to 2x2), so the section shows what it holds.
                    int tag_count = 0;
                    for (const auto& it : group.items)
                        if (it.is_tag) ++tag_count;
                    const int n = (std::min)(tag_count, 4);
                    const float d = 8.0f * scale_;
                    const float step = d + 3.0f * scale_;
                    const float cx = (slot.rc.left + slot.rc.right) * 0.5f;
                    const float cy = (slot.rc.top + slot.rc.bottom) * 0.5f;
                    int shown = 0;
                    for (const auto& it : group.items) {
                        if (!it.is_tag) continue;
                        const float ox = n <= 1 ? 0.0f : (shown % 2 == 0 ? -0.5f : 0.5f) * step;
                        const float oy = n <= 2 ? 0.0f : (shown < 2 ? -0.5f : 0.5f) * step;
                        MakeBrush(dc, it.tag_dot.a > 0.0f ? it.tag_dot : theme.accent, brFillHover_);
                        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + ox, cy + oy), d * 0.5f, d * 0.5f),
                                        brFillHover_.get());
                        if (++shown >= n) break;
                    }
                    continue;
                }
                std::wstring glyph = group.icon_glyph;
                if (glyph.empty() && !group.items.empty())
                    glyph = group.items.front().icon_glyph;
                if (glyph.empty()) glyph = kIconFolder;
                const int rail_svg = FluentSvgIdForGlyph(glyph);
                const float rail_icon = 20.0f * scale_;
                const float rail_pad_x = (slot.rc.right - slot.rc.left - rail_icon) * 0.5f;
                const float rail_pad_y = (slot.rc.bottom - slot.rc.top - rail_icon) * 0.5f;
                const D2D1_RECT_F rail_rc = D2D1::RectF(
                    slot.rc.left + rail_pad_x, slot.rc.top + rail_pad_y,
                    slot.rc.right - rail_pad_x, slot.rc.bottom - rail_pad_y);
                if (group.extension_icon_id == 0 && ThemedSidebarIcons(glass_style_.Workspace()) &&
                    SectionIcon(group.id) != command_icons::Icon::None) {
                    // 主题包: the section's line icon in its tone, as the wide header draws it.
                    DrawThemedSidebarIcon(SectionIcon(group.id), rail_rc, SectionTone(group.id, theme), theme);
                } else if (group.extension_icon_id != 0) {
                    const D2D1_COLOR_F ext_ink = ExtensionToneInk(group.extension_icon_tone, theme, theme.text_secondary);
                    DrawExtensionIcon(dc, group.extension_icon_id, rail_rc, ext_ink, &theme, std::max(1.0f, 1.3f * scale_));
                } else if (IsHighContrast() || rail_svg == 0 || !DrawFluentSvg(rail_svg, rail_rc, 1.0f, nullptr, true)) {
                    const std::wstring fallback = group.header.empty()
                        ? std::wstring(L"?") : group.header.substr(0, 1);
                    DrawIconText(slot.rc.left, slot.rc.top, slot.rc.right - slot.rc.left,
                        slot.rc.bottom - slot.rc.top, glyph, fallback,
                        theme.text_secondary, 0.92f);
                }
                if (group.badge_count > 0) {
                    // 网络位置: devices found on this network that the user has
                    // not looked at yet.
                    IDWriteTextFormat* fmt = compositor_->SmallFormat();
                    wchar_t num[4]{};
                    if (group.badge_count > 9) wcscpy_s(num, L"9+");
                    else num[0] = static_cast<wchar_t>(L'0' + group.badge_count);
                    const float d = 14.0f * scale_;
                    const float badge_w = group.badge_count > 9 ? d * 1.45f : d;
                    const D2D1_RECT_F b = D2D1::RectF(rail_rc.right - badge_w * 0.4f, rail_rc.top - d * 0.45f,
                                                      rail_rc.right + badge_w * 0.6f, rail_rc.top + d * 0.55f);
                    MakeBrush(dc, theme.accent, brAccent_);
                    dc->FillRoundedRectangle(D2D1::RoundedRect(b, d * 0.5f, d * 0.5f), brAccent_.get());
                    const DWRITE_TEXT_ALIGNMENT oldAlign = fmt->GetTextAlignment();
                    const DWRITE_PARAGRAPH_ALIGNMENT oldPara = fmt->GetParagraphAlignment();
                    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    MakeBrush(dc, theme.accent_text, brText_);
                    // 数量保持原来的居中格式和矩形，Auto 使用布局通道绘制。
                    if (!DrawAutoTextLayout(compositor_, fmt, brText_.get(), num, b, D2D1_DRAW_TEXT_OPTIONS_NONE))
                    dc->DrawText(num, static_cast<UINT32>(wcslen(num)), fmt, b, brText_.get(),
                                 D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
                    fmt->SetTextAlignment(oldAlign);
                    fmt->SetParagraphAlignment(oldPara);
                } else if (!IsHighContrast()) {
                    // A folded section names how many rows it hides, on a quiet chip.
                    int hidden_rows = 0;
                    for (const auto& it : group.items)
                        if (it.indent == 0 && !it.workspace_empty && !it.starred_child) ++hidden_rows;
                    if (hidden_rows > 0) {
                        wchar_t num[4]{};
                        if (hidden_rows > 9) wcscpy_s(num, L"9+");
                        else num[0] = static_cast<wchar_t>(L'0' + hidden_rows);
                        const float d = 14.0f * scale_;
                        const float chip_w = hidden_rows > 9 ? d * 1.45f : d;
                        const D2D1_RECT_F b = D2D1::RectF(rail_rc.right - chip_w * 0.4f, rail_rc.top - d * 0.45f,
                                                          rail_rc.right + chip_w * 0.6f, rail_rc.top + d * 0.55f);
                        const D2D1_COLOR_F chip = glass_mode ? theme.fill_input
                                                          : dark_ui ? D2D1_COLOR_F{0.24f, 0.25f, 0.25f, 1.0f}
                                                                    : D2D1_COLOR_F{0.88f, 0.89f, 0.87f, 1.0f};
                        painter_.FillRoundedRect(b, d * 0.5f, chip);
                        painter_.DrawText(num, b, compositor_->SmallFormat(), theme.text_secondary,
                                          fluent::HorizontalAlignment::Center, chip);
                    }
                }
                continue;
            }
            if (slot.kind == SidebarSlot::RailMore) {
                // "+N": rows of this section that did not fit on the rail.
                wchar_t label[16]{};
                swprintf_s(label, L"+%d", slot.batch);
                const float cw = 30.0f * scale_;
                const float ch = 20.0f * scale_;
                const float cx = (slot.rc.left + slot.rc.right) * 0.5f;
                const float cy = (slot.rc.top + slot.rc.bottom) * 0.5f;
                const D2D1_RECT_F chip = D2D1::RectF(cx - cw * 0.5f, cy - ch * 0.5f,
                                                     cx + cw * 0.5f, cy + ch * 0.5f);
                MakeBrush(dc, theme.fill_hover, brFillSelected_);
                FillRoundedRect(dc, brFillSelected_.get(), chip.left, chip.top, cw, ch, ch * 0.5f);
                IDWriteTextFormat* fmt = compositor_->SmallFormat();
                const DWRITE_TEXT_ALIGNMENT oldAlign = fmt->GetTextAlignment();
                const DWRITE_PARAGRAPH_ALIGNMENT oldPara = fmt->GetParagraphAlignment();
                fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                MakeBrush(dc, theme.text_secondary, brText_);
                if (IsHighContrast() || !compositor_->DrawLumaText(label, fmt, chip, theme.text_secondary,
                                                                   theme.bg, DWRITE_TEXT_ALIGNMENT_CENTER))
                    // 文本通道拒绝时保留原居中格式和矩形，先尝试布局通道。
                    if (!DrawAutoTextLayout(compositor_, fmt, brText_.get(), label, chip, D2D1_DRAW_TEXT_OPTIONS_NONE))
                    dc->DrawText(label, static_cast<UINT32>(wcslen(label)), fmt, chip, brText_.get(),
                                 D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
                fmt->SetTextAlignment(oldAlign);
                fmt->SetParagraphAlignment(oldPara);
                continue;
            }
            if (slot.group < 0 || slot.item < 0) continue;
            const auto& item = vm.sidebar[slot.group].items[slot.item];
            const bool pill_row = isPillSlot(slot);
            const bool selected = (!pill_row && isSelectedSlot(slot)) || item.tab_active;
            const bool hovered = !pill_row && !plate_live && IsHovered(vm, HitTestResult::SidebarItem, slot.run);
            if ((selected || hovered || slot.run == vm.sidebar_drop_index) &&
                !glass_style_.Draw(selected ? GlassPart::Selected : GlassPart::Hover, slot.rc, hovered)) {
                MakeBrush(dc, selected ? theme.fill_selected : theme.fill_hover, brFillSelected_);
                FillRoundedRect(dc, brFillSelected_.get(), slot.rc.left, slot.rc.top,
                    slot.rc.right - slot.rc.left, slot.rc.bottom - slot.rc.top,
                    theme.radius_control * scale_);
            }
            if (item.is_tag) {
                // One colored dot per tag, the same color as the wide sidebar's.
                const float r = 6.0f * scale_;
                const D2D1_POINT_2F c = D2D1::Point2F((slot.rc.left + slot.rc.right) * 0.5f,
                                                      (slot.rc.top + slot.rc.bottom) * 0.5f);
                const D2D1_COLOR_F dot_color = item.tag_dot.a > 0 ? item.tag_dot : theme.accent;
                MakeBrush(dc, dot_color, brFillHover_);
                dc->FillEllipse(D2D1::Ellipse(c, r, r), brFillHover_.get());
                continue;
            }
            if (draw_rail_tile(slot, item)) continue;
            const D2D1_COLOR_F iconColor = item.icon_color.a > 0 ? item.icon_color
                                         : item.tag_dot.a > 0 ? item.tag_dot : theme.text;
            const int svg_id = item.is_tag ? 0 : FluentSvgIdForGlyph(item.icon_glyph);
            const float icon = 20.0f * scale_;
            const float pad_x = (slot.rc.right - slot.rc.left - icon) * 0.5f;
            const float pad_y = (slot.rc.bottom - slot.rc.top - icon) * 0.5f;
            const D2D1_RECT_F icon_rc = D2D1::RectF(slot.rc.left + pad_x, slot.rc.top + pad_y,
                                                    slot.rc.right - pad_x, slot.rc.bottom - pad_y);
            const bool thumbnail = item.icon_thumbnail && !item.icon_path.empty() &&
                !(item.icon_thumbnail_attrs & FILE_ATTRIBUTE_DIRECTORY);
            const bool bitmap = thumbnail && DrawSidebarContentThumbnail(thumbnail_cache_, dc, icon_rc, item, notify_hwnd_) == PreviewDrawResult::Bitmap;
            // 主题包: the rail takes the same line icons as the wide rows (not the colour pictures).
            const command_icons::Icon themed_rail = ThemedSidebarIcons(glass_style_.Workspace()) && !item.is_tag && item.extension_icon_id == 0 &&
                item.workspace_index < 0 && !item.icon_thumbnail
                ? command_icons::FromGlyph(item.icon_glyph) : command_icons::Icon::None;
            if (item.extension_icon_id != 0) {
                const D2D1_COLOR_F ext_ink = ExtensionToneInk(item.extension_icon_tone, theme, iconColor);
                DrawExtensionIcon(dc, item.extension_icon_id, icon_rc, ext_ink, &theme, std::max(1.0f, 1.3f * scale_));
            } else if (!bitmap && themed_rail == command_icons::Icon::Folder && icon_theme_cache_.Covers(item.label, true) &&
                       icon_theme_cache_.TryDraw(dc, command_icons::CenteredBounds(icon_rc, 16.0f * scale_), item.label, true,
                                                 false, theme)) {
            } else if (!bitmap && themed_rail != command_icons::Icon::None) {
                const bool star = themed_rail == command_icons::Icon::StarFilled || themed_rail == command_icons::Icon::Star;
                DrawThemedSidebarIcon(star ? command_icons::Icon::Star : themed_rail, icon_rc,
                                      star ? SectionTone(7, theme)
                                           : glass_style_.Workspace() ? theme.text_secondary : theme.accent, theme);
            } else if (!bitmap && (IsHighContrast() || svg_id == 0 ||
                !DrawFluentSvg(svg_id, icon_rc, 1.0f, nullptr, true))) {
                DrawIconText(slot.rc.left, slot.rc.top, slot.rc.right - slot.rc.left,
                    slot.rc.bottom - slot.rc.top, item.icon_glyph, item.fallback_text,
                    iconColor, 0.92f);
            }
            if (item.icon_thumbnail_checkable) {
                const auto check = D2D1::RectF(slot.rc.right - 19.0f * scale_, slot.rc.bottom - 19.0f * scale_,
                    slot.rc.right - scale_, slot.rc.bottom - scale_);
                DrawSidebarThumbnailCheck(painter_, check, item, notify_hwnd_);
            }
            if (item.tab_row && item.tab_number > 0 && item.tab_number <= 9) {
                // Rail tab icons carry their Ctrl+N number.
                IDWriteTextFormat* fmt = compositor_->SmallFormat();
                const wchar_t num[2] = {static_cast<wchar_t>(L'0' + item.tab_number), 0};
                const float d = 14.0f * scale_;
                const D2D1_RECT_F b = D2D1::RectF(icon_rc.right - d * 0.45f, icon_rc.bottom - d * 0.55f,
                                                  icon_rc.right + d * 0.55f, icon_rc.bottom + d * 0.45f);
                MakeBrush(dc, item.tab_active ? theme.accent : theme.text_secondary, brAccent_);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F((b.left + b.right) * 0.5f,
                    (b.top + b.bottom) * 0.5f), d * 0.5f, d * 0.5f), brAccent_.get());
                // Center with DirectWrite alignment on the shared format, then
                // put its alignment back for the other users.
                const DWRITE_TEXT_ALIGNMENT oldAlign = fmt->GetTextAlignment();
                const DWRITE_PARAGRAPH_ALIGNMENT oldPara = fmt->GetParagraphAlignment();
                fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                MakeBrush(dc, HexColor(0xFFFFFF), brText_);
                if (IsHighContrast() || !compositor_->DrawLumaText(std::wstring_view(num, 1), fmt, b,
                                                                   HexColor(0xFFFFFF), theme.bg,
                                                                   DWRITE_TEXT_ALIGNMENT_CENTER))
                    // 序号继续使用原居中格式和矩形，文本通道拒绝后先绘制布局。
                    if (!DrawAutoTextLayout(compositor_, fmt, brText_.get(), std::wstring_view(num, 1), b, D2D1_DRAW_TEXT_OPTIONS_NONE))
                    dc->DrawText(num, 1, fmt, b, brText_.get(), D2D1_DRAW_TEXT_OPTIONS_NONE,
                                 DWRITE_MEASURING_MODE_NATURAL);
                fmt->SetTextAlignment(oldAlign);
                fmt->SetParagraphAlignment(oldPara);
            }
        }
        if (label_layer) dc->PopLayer();
        dc->PopAxisAlignedClip();
        return;
    }


    // Sidebar row reorder (pulse_motion_v2 qareorder; quick-access rows, tabs
    // and tags): the held row lifts and rides the cursor while the rows it
    // passes slide aside to open its slot.
    // It paints last so the rows sliding under it never cover the card.
    std::vector<size_t> paint_order(slots.size());
    for (size_t k = 0; k < slots.size(); ++k) paint_order[k] = k;
    int pin_slot = -1;
    float pin_pitch = 0.0f;
    const bool pin_live = vm.sidebar_pin_drag_index >= 0 && sm.animations && !IsHighContrast();
    if (pin_live) {
        for (size_t k = 0; k < slots.size(); ++k) {
            const auto& slot = slots[k];
            if (slot.group < 0 || slot.item < 0 || slot.kind == SidebarSlot::Header) continue;
            if (slot.run != vm.sidebar_pin_drag_index) continue;
            pin_slot = static_cast<int>(k);
            break;
        }
    }
    if (pin_slot >= 0) {
        const auto& held = slots[static_cast<size_t>(pin_slot)];
        pin_pitch = held.rc.bottom - held.rc.top;
        if (static_cast<size_t>(pin_slot) + 1 < slots.size() &&
            slots[static_cast<size_t>(pin_slot) + 1].group == held.group &&
            slots[static_cast<size_t>(pin_slot) + 1].rc.top > held.rc.top)
            pin_pitch = slots[static_cast<size_t>(pin_slot) + 1].rc.top - held.rc.top;
        else if (pin_slot > 0 && slots[static_cast<size_t>(pin_slot) - 1].group == held.group &&
                 slots[static_cast<size_t>(pin_slot) - 1].rc.top < held.rc.top)
            pin_pitch = held.rc.top - slots[static_cast<size_t>(pin_slot) - 1].rc.top;
        paint_order.erase(paint_order.begin() + pin_slot);
        paint_order.push_back(static_cast<size_t>(pin_slot));
        if (sm.pin_run != held.run) {
            sm.pin_run = held.run;
            sm.pin_lift_start = motion_now_;
            sm.pin_offsets.clear();
            sm.pin_last = motion_now_;
        }
        const float held_c = (held.rc.top + held.rc.bottom) * 0.5f;
        const float gap = vm.sidebar_pin_gap_line_y;
        const float dt = static_cast<float>(motion_now_ > sm.pin_last ? motion_now_ - sm.pin_last : 0);
        sm.pin_last = motion_now_;
        const float follow = 1.0f - std::exp(-(std::min)(dt, 64.0f) / 55.0f);
        bool sliding = false;
        for (const auto& slot : slots) {
            if (slot.group != held.group || slot.item < 0 || slot.kind == SidebarSlot::Header ||
                slot.run == held.run) continue;
            const float c = (slot.rc.top + slot.rc.bottom) * 0.5f;
            float target = 0.0f;
            if (gap > 0.0f) {
                if (c > held_c && c < gap) target = -pin_pitch;
                else if (c < held_c && c > gap) target = pin_pitch;
            }
            float& cur = sm.pin_offsets[slot.run];
            cur += (target - cur) * follow;
            if (std::fabs(target - cur) < 0.4f) cur = target;
            else sliding = true;
        }
        const uint64_t lift_ms = motion_now_ - sm.pin_lift_start;
        if (sliding || lift_ms < static_cast<uint64_t>(motion::SpringSettleMs(motion::spring::Pop)))
            RequestMotionFrame();
    } else if (sm.pin_run >= 0) {
        sm.pin_run = -1;
        sm.pin_offsets.clear();
    }
    // Per-row transform for the reorder; restores on every exit of the body.
    struct RowXform {
        ID2D1DeviceContext* dc = nullptr;
        D2D1_MATRIX_3X2_F saved{};
        bool active = false;
        void Apply(ID2D1DeviceContext* d, const D2D1_MATRIX_3X2_F& m) {
            dc = d;
            dc->GetTransform(&saved);
            dc->SetTransform(m * saved);
            active = true;
        }
        ~RowXform() { if (active) dc->SetTransform(saved); }
    };

    if (!IsHighContrast() && !reordering && !collapse_anim_) {
        std::vector<std::pair<int, D2D1_RECT_F>> icons;
        icons.reserve(slots.size());
        for (const auto& slot : slots) {
            if (slot.group < 0) continue;
            if (slot.kind == SidebarSlot::Header) {
                icons.emplace_back(FluentSvgIdForGlyph(vm.sidebar[slot.group].icon_glyph),
                                   painter_.SidebarSectionHeaderIconRect(slot.rc));
            } else if (slot.item >= 0) {
                const auto& item = vm.sidebar[slot.group].items[slot.item];
                if (item.is_tag || item.tab_row) continue;
                if (slot.kind == SidebarSlot::Drive)
                    icons.emplace_back(FluentSvgIdForGlyph(item.icon_glyph), painter_.DriveSidebarItemIconRect(slot.rc));
                else if (slot.kind == SidebarSlot::Item)
                    icons.emplace_back(FluentSvgIdForGlyph(item.icon_glyph), painter_.SidebarItemIconRect(slot.rc, item.status_dot));
            }
        }
        PrepareFluentSvgBitmaps(icons);
    }

    ++sm.count_epoch;
    for (const size_t paint_k : paint_order) {
        const auto& slot = slots[paint_k];
        struct RowClip {
            ID2D1DeviceContext* dc;
            bool active;
            ~RowClip() { if (active) dc->PopAxisAlignedClip(); }
        } clip{dc, slot.clip.bottom > slot.clip.top};
        if (clip.active) dc->PushAxisAlignedClip(slot.clip, D2D1_ANTIALIAS_MODE_ALIASED);
        RowXform row_xform;
        if (pin_slot >= 0 && slot.group == slots[static_cast<size_t>(pin_slot)].group &&
            slot.item >= 0 && slot.kind != SidebarSlot::Header) {
            if (static_cast<int>(paint_k) == pin_slot) {
                const float t = static_cast<float>(motion_now_ - sm.pin_lift_start);
                const float lift = motion::SpringProgress(motion::spring::Pop, t);
                const float s_ = 1.0f + 0.03f * lift;
                const D2D1_POINT_2F c = D2D1::Point2F((slot.rc.left + slot.rc.right) * 0.5f,
                                                      (slot.rc.top + slot.rc.bottom) * 0.5f);
                row_xform.Apply(dc, D2D1::Matrix3x2F::Scale(s_, s_, c) *
                                    D2D1::Matrix3x2F::Translation(0.0f, vm.sidebar_pin_drag_dy));
            } else if (auto it = sm.pin_offsets.find(slot.run);
                       it != sm.pin_offsets.end() && it->second != 0.0f) {
                row_xform.Apply(dc, D2D1::Matrix3x2F::Translation(0.0f, it->second));
            }
        }
        if (slot.kind == SidebarSlot::Header) {
            apply_band(slot.rc);
            fluent::SidebarSectionHeaderSpec header;
            header.bounds = slot.rc;
            std::wstring workspace_header;
            header.text = vm.sidebar[slot.group].header;
            if (vm.sidebar[slot.group].add_action == SidebarAddAction::SaveWorkspace) {
                int count = 0;
                for (const auto& entry : vm.sidebar[slot.group].items)
                    if (entry.workspace_index >= 0) ++count;
                workspace_header = vm.sidebar[slot.group].header + L"  " + std::to_wstring(count);
                header.text = workspace_header;
            }
            const SidebarGroup& group = vm.sidebar[slot.group];
            header.expanded = !group.collapsed;
            header.glyph = group.icon_glyph;
            if (group.extension_icon_id != 0 && header.glyph.empty()) header.glyph = L" ";
            header.has_trailing_action = group.add_action != SidebarAddAction::None;
            const bool themed_header = ThemedSidebarIcons(glass_style_.Workspace()) && group.extension_icon_id == 0 &&
                                       SectionIcon(group.id) != command_icons::Icon::None;
            const int header_svg = group.extension_icon_id != 0 || themed_header ? 0 : FluentSvgIdForGlyph(header.glyph);
            if (themed_header && header.glyph.empty()) header.glyph = L" ";
            header.skip_glyph = group.extension_icon_id != 0 || themed_header ||
                (!IsHighContrast() && header_svg != 0 && EnsureFluentSvg(header_svg, true));
            // 画廊式分组标题：玻璃模式只留一行灰色小字，不带图标。
            const bool quiet_header = glass_style_.Workspace() && !IsHighContrast() && group.extension_icon_id == 0;
            if (quiet_header) { header.glyph = {}; header.skip_glyph = false; }
            // The section being dragged stays lit for the whole gesture.
            const bool header_dragging = vm.sidebar_group_drag_id >= 0 &&
                group.id == vm.sidebar_group_drag_id;
            // #80: on a navigable section the title is a link and lights on
            // its own; the rest of the row keeps the fold hover.
            const bool title_hot = group.navigable && !header_dragging &&
                IsHovered(vm, HitTestResult::SidebarHeader, slot.group, 1);
            header.state.hovered = header_dragging ||
                (!title_hot && IsHovered(vm, HitTestResult::SidebarHeader, slot.group));
            if (title_hot) {
                painter_.FillRoundedRect(
                    painter_.SidebarSectionHeaderTitleRect(slot.rc, group.header,
                                                           (!quiet_header && !group.icon_glyph.empty()) || group.extension_icon_id != 0),
                    6.0f * scale_, theme.fill_hover);
            }
            painter_.DrawSidebarSectionHeader(header);
            if (group.extension_icon_id != 0) {
                const D2D1_RECT_F hr = painter_.SidebarSectionHeaderIconRect(slot.rc);
                const float side = std::min(hr.right - hr.left, hr.bottom - hr.top);
                const float cx = 0.5f * (hr.left + hr.right);
                const float cy = 0.5f * (hr.top + hr.bottom);
                const D2D1_RECT_F sq = D2D1::RectF(cx - side * 0.5f, cy - side * 0.5f, cx + side * 0.5f, cy + side * 0.5f);
                const D2D1_COLOR_F ext_ink = ExtensionToneInk(group.extension_icon_tone, theme, theme.text_secondary);
                DrawExtensionIcon(dc, group.extension_icon_id, sq, ext_ink, &theme, std::max(1.0f, 1.2f * scale_));
            } else if (themed_header && !quiet_header) {
                DrawThemedSidebarIcon(SectionIcon(group.id), painter_.SidebarSectionHeaderIconRect(slot.rc),
                                      glass_style_.Workspace() && group.id != 7 ? theme.text_secondary
                                                                                : SectionTone(group.id, theme), theme);
            } else if (header.skip_glyph) {
                DrawFluentSvg(header_svg, painter_.SidebarSectionHeaderIconRect(slot.rc),
                              1.0f, nullptr, true);
            }
            if (vm.sidebar[slot.group].add_action == SidebarAddAction::PinToApp) {
                const bool pin_hot = IsHovered(vm, HitTestResult::SidebarHeaderAction, slot.group);
                if (pin_hot) {
                    painter_.FillRoundedRect(
                        D2D1::RectF(slot.rc.right - 52.0f * scale_, slot.rc.top + 3.0f * scale_,
                                    slot.rc.right - 28.0f * scale_, slot.rc.bottom - 3.0f * scale_),
                        4.0f * scale_, theme.fill_hover);
                }
                const D2D1_COLOR_F header_icon_ink =
                    (glass_mode && painter_.GlassVeilAlpha() < 0.36f)
                        ? (dark_ui ? HexColor(0xFFFFFF, 0.98f) : HexColor(0x06090F, 0.96f))
                        : theme.text_secondary;
                const D2D1_COLOR_F pin_col = (vm.sidebar[slot.group].pin_active || pin_hot) && !IsHighContrast()
                    ? theme.accent : header_icon_ink;
                DrawIconText(slot.rc.right - 52.0f * scale_, slot.rc.top,
                    24.0f * scale_, slot.rc.bottom - slot.rc.top,
                    vm.sidebar[slot.group].pin_active ? L"\xE840" : L"\xE718", L"P", pin_col, 0.72f);
            } else if (vm.sidebar[slot.group].add_action != SidebarAddAction::None) {
                const D2D1_COLOR_F add_ink =
                    (glass_mode && painter_.GlassVeilAlpha() < 0.36f)
                        ? (dark_ui ? HexColor(0xFFFFFF, 0.98f) : HexColor(0x06090F, 0.96f))
                        : theme.text_secondary;
                DrawIconText(slot.rc.right - 52.0f * scale_, slot.rc.top,
                    24.0f * scale_, slot.rc.bottom - slot.rc.top,
                    kIconAdd, L"+", add_ink, 0.72f);
            }
            continue;
        }
        if (slot.kind == SidebarSlot::TrayPanel) {
            // Shelf redesign: strip / drop / shelf. Sample the tray's own local
            // rect on the L0 shell so 暂存区 always matches the exact backdrop
            // directly behind it (even over split dark+gold bottoms).
            pop_content();
            if (per_band_glass) {
                const auto tm = glass_luma_grid_.SampleZonePx(
                    slot.rc, frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 8);
                theme = MakeGlassZoneTheme(glass_base_theme_, tm, true, GlassZoneRole::Chrome);
                dark_ui = tm.light_ink;
                accent_fg = GlassAccentInk(theme.accent, dark_ui);
                active_band = -1;
                ApplyZoneSurface(theme, true, tm.recommended_veil_alpha);
            }
            DrawTrayShelf(vm, slot.rc, theme);
            push_content();
            continue;
        }
        if (slot.kind == SidebarSlot::TrayRelease) continue;
        apply_band(slot.rc);
        if (slot.group < 0 || slot.item < 0) continue;

        const auto& item = vm.sidebar[slot.group].items[slot.item];
        if (item.workspace_empty && !compact) {
            if (glass_mode) {
                const D2D1_COLOR_F card_fill = dark_ui
                    ? D2D1::ColorF(0.045f, 0.062f, 0.100f, 0.24f)
                    : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f);
                painter_.FillRoundedRect(slot.rc, 8.0f * scale_, card_fill);
                painter_.StrokeRoundedRect(slot.rc, 8.0f * scale_, theme.stroke_card);
                DrawGlassCapsuleSpecularRim(dc, slot.rc, 8.0f * scale_, scale_, dark_ui, false);
            } else if (glass_style_.Active() && !IsHighContrast()) {
                // 画廊式的浅描边分区：它不是玻璃，里面的“保存当前分栏”按钮才是唯一一层玻璃。
                painter_.FillRoundedRect(slot.rc, 18.0f * scale_, dark_ui ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.035f)
                                                                           : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f));
                painter_.StrokeRoundedRect(slot.rc, 18.0f * scale_, dark_ui ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)
                                                                             : D2D1::ColorF(0.10f, 0.20f, 0.40f, 0.10f));
            } else if (!glass_style_.Widget(GlassWidget::Card, slot.rc, {})) {
                painter_.StrokeRoundedRect(slot.rc, 8.0f * scale_, theme.stroke_card);
            }
            if (slot.rc.bottom - slot.rc.top >= 60.0f * scale_)   // the compact card has no room for it
            painter_.DrawWrappedCaption(item.label,
                D2D1::Point2F(slot.rc.left + 12.0f * scale_, slot.rc.top + 10.0f * scale_),
                (std::max)(1.0f, slot.rc.right - slot.rc.left - 24.0f * scale_), theme.text_secondary);
            const auto button = WorkspaceActionRect(slot.rc, scale_, 4);
            const bool hot = IsHovered(vm, HitTestResult::SidebarWorkspaceAction, slot.run, 4);
            const D2D1_COLOR_F btn_fill = glass_mode
                ? (dark_ui
                    ? (hot ? BlendOver(theme.fill_selected, D2D1::ColorF(0.045f, 0.062f, 0.100f, 0.42f))
                           : D2D1::ColorF(0.045f, 0.062f, 0.100f, 0.34f))
                    : (hot ? theme.fill_selected
                           : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f)))
                : (hot ? theme.fill_hover : WithAlpha(theme.accent, 0.08f));
            const D2D1_COLOR_F btn_ink = glass_mode ? theme.text : accent_fg;
            if (glass_mode || !glass_style_.Widget(GlassWidget::Button, button, {.hovered = hot}))
                painter_.FillRoundedRect(button, 6.0f * scale_, btn_fill);
            if (glass_mode) {
                painter_.StrokeRoundedRect(button, 6.0f * scale_, theme.stroke_card);
                DrawGlassCapsuleSpecularRim(dc, button, 6.0f * scale_, scale_, dark_ui, hot);
            }
            DrawIconText(button.left + 6.0f * scale_, button.top, 24.0f * scale_, button.bottom - button.top,
                         kIconAdd, L"+", btn_ink, 0.72f);
            painter_.DrawText(item.detail,
                D2D1::RectF(button.left + 30.0f * scale_, button.top, button.right - 6.0f * scale_, button.bottom),
                compositor_->SmallFormat(), btn_ink, fluent::HorizontalAlignment::Center);
            continue;
        }
        if (item.workspace_child_number > 0 && !compact) {
            const bool held = vm.sidebar_pin_drag_index == slot.run;
            const bool hot = held || IsHovered(vm, HitTestResult::SidebarItem, slot.run);
            if (hot && (!glass_style_.Active() || !plate_live || clip.active))
                painter_.FillRoundedRect(slot.rc, 5.0f * scale_, theme.fill_hover);
            const float left = slot.rc.left + (46.0f - static_cast<float>(item.indent) * 16.0f) * scale_;
            MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
            dc->DrawLine(D2D1::Point2F(left - 9.0f * scale_, slot.rc.top - 2.0f * scale_),
                         D2D1::Point2F(left - 9.0f * scale_, slot.rc.bottom + 2.0f * scale_), brStrokeDivider_.get(), scale_);
            const auto badge = D2D1::RectF(left, slot.rc.top + 5.0f * scale_, left + 16.0f * scale_, slot.rc.top + 21.0f * scale_);
            painter_.FillRoundedRect(badge, 3.0f * scale_, WithAlpha(theme.accent, 0.12f));
            painter_.DrawText(std::to_wstring(item.workspace_child_number), badge, compositor_->SmallFormat(), theme.accent, fluent::HorizontalAlignment::Center);
            painter_.DrawText(item.label, D2D1::RectF(left + 22.0f * scale_, slot.rc.top, (std::max)(left + 22.0f * scale_, slot.rc.right - 28.0f * scale_), slot.rc.bottom), compositor_->SmallFormat(), theme.text_secondary);
            const wchar_t* glyph = L"\xE80A";
            switch (item.workspace_child_view) {
            case ViewMode::Details: glyph = L"\xE14C"; break;
            case ViewMode::List: glyph = L"\xE8FD"; break;
            case ViewMode::Tiles: glyph = command_icons::kGlyphViewTiles; break;      // ECA5/E8A9 were 中图标's grid
            case ViewMode::Content: glyph = command_icons::kGlyphViewContent; break;
            case ViewMode::ExtraLargeIcons: glyph = command_icons::kGlyphViewXL; break;
            case ViewMode::LargeIcons: glyph = command_icons::kGlyphViewLarge; break;
            case ViewMode::SmallIcons: glyph = command_icons::kGlyphViewSmall; break;
            default: break;
            }
            if (hot) glyph = L"\xE784";
            DrawIconText(slot.rc.right - 26.0f * scale_, slot.rc.top, 22.0f * scale_, slot.rc.bottom - slot.rc.top,
                         glyph, L"", theme.text_secondary, 0.62f);
            continue;
        }
        // Motion v2 "dropbin": a row whose count changes (files dropped on the
        // 回收站, items tagged) gulps - a quick squeeze that springs back past
        // rest - under an accent wash, while its count rolls to the new value.
        float count_roll = 1.0f;
        bool count_down = false;
        const std::wstring* count_prev = nullptr;
        if (item.path == L"pulse:starred") {
            sm.star_dest = slot.rc;
            sm.star_dest_epoch = sm.count_epoch;
        }
        if (!item.path.empty() && slot.kind != SidebarSlot::Drive && !item.tab_row) {
            std::wstring now_count;
            if (item.path == L"pulse:recycle") now_count = item.detail;
            else if (item.show_count || item.count > 0) now_count = std::to_wstring((std::min)(item.count, 99));
            auto [found, fresh] = sm.counts.try_emplace(item.path);
            SidebarMotion::CountRoll& cr = found->second;
            const bool seen_last_frame = !fresh && cr.epoch + 1 == sm.count_epoch;
            if (seen_last_frame && sm.animations && cr.last != now_count &&
                !now_count.empty() && !cr.last.empty()) {
                cr.prev = cr.last;
                cr.start = motion_now_ ? motion_now_ : 1;
                cr.down = wcstol(now_count.c_str(), nullptr, 10) < wcstol(cr.last.c_str(), nullptr, 10);
            }
            cr.last = std::move(now_count);
            cr.epoch = sm.count_epoch;
            if (cr.start) {
                constexpr motion::SpringSpec kGulp{420.0f, 20.0f};  // HTML "bouncy"
                constexpr float kSqueezeMs = 90.0f;
                const float t = static_cast<float>(motion_now_ - cr.start);
                if (t >= 760.0f) {
                    cr.start = 0;
                } else {
                    count_roll = t >= static_cast<float>(motion::SpringSettleMs(motion::spring::Smooth))
                        ? 1.0f : motion::SpringProgress(motion::spring::Smooth, t);
                    count_down = cr.down;
                    count_prev = &cr.prev;
                    const float squeeze = t < kSqueezeMs
                        ? motion::EaseOutCubic(t / kSqueezeMs)
                        : 1.0f - motion::SpringProgress(kGulp, t - kSqueezeMs);
                    const float g = 1.0f - 0.07f * squeeze;
                    if (!row_xform.active) {
                        const D2D1_POINT_2F c = D2D1::Point2F((slot.rc.left + slot.rc.right) * 0.5f,
                                                              (slot.rc.top + slot.rc.bottom) * 0.5f);
                        row_xform.Apply(dc, D2D1::Matrix3x2F::Scale(g, g, c));
                    }
                    const float wash = 1.0f - t / 760.0f;
                    MakeBrush(dc, WithAlpha(theme.accent, (dark_ui ? 0.30f : 0.22f) * wash * wash), brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), slot.rc.left, slot.rc.top,
                        slot.rc.right - slot.rc.left, slot.rc.bottom - slot.rc.top,
                        theme.radius_control * scale_);
                    RequestMotionFrame();
                }
            }
        }
        fluent::ControlState state;
        state.selected = isSelectedSlot(slot);
        state.hovered = IsHovered(vm, HitTestResult::SidebarItem, slot.run) ||
            IsHovered(vm, HitTestResult::SidebarItemAction, slot.run) ||
            IsHovered(vm, HitTestResult::SidebarItemExpand, slot.run) ||
            IsHovered(vm, HitTestResult::SidebarBarSwitch, slot.run);
        // Rows of the section being reordered stay lit like its header, and the
        // dragged pin row reads as held.
        if (vm.sidebar_group_drag_id >= 0 &&
            vm.sidebar[slot.group].id == vm.sidebar_group_drag_id) state.hovered = true;
        if (vm.sidebar_pin_drag_index >= 0 && slot.run == vm.sidebar_pin_drag_index)
            state.hovered = true;
        const bool row_hot = state.hovered;
        // The gliding plate paints the hover under ordinary rows.
        if (plate_live && !clip.active && !(item.tab_row && item.tab_active)) state.hovered = false;
        if (item.tab_row && item.tab_active) {
            // Active tab: raised card with an accent bar, like the top strip's
            // active tab plate.
            state.selected = false;
            if (glass_style_.Draw(GlassPart::Tab, slot.rc, row_hot)) {
                state.hovered = false;
            } else {
                const float r = theme.radius_control * scale_;
                MakeBrush(dc, glass_mode ? theme.tab_active_bg
                                         : dark_ui ? D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 0.10f} : HexColor(0xFFFFFF), brFillSelected_);
                FillRoundedRect(dc, brFillSelected_.get(), slot.rc.left, slot.rc.top,
                    slot.rc.right - slot.rc.left, slot.rc.bottom - slot.rc.top, r);
                MakeBrush(dc, theme.stroke_card, brStrokeCard_);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(slot.rc.left + 0.5f, slot.rc.top + 0.5f,
                    slot.rc.right - 0.5f, slot.rc.bottom - 0.5f), r, r), brStrokeCard_.get(), 1.0f);
            }
            const float barH = (slot.rc.bottom - slot.rc.top) - 16.0f * scale_;
            MakeBrush(dc, item.tag_dot.a > 0.0f ? item.tag_dot : theme.accent, brAccent_);
            FillRoundedRect(dc, brAccent_.get(), slot.rc.left + 1.0f * scale_,
                slot.rc.top + 8.0f * scale_, 3.0f * scale_, barH, 1.5f * scale_);
        } else if (item.tab_row) {
            state.selected = false;
        }
        if (item.tab_row && item.flash > 0.0f) {
            MakeBrush(dc, WithAlpha(theme.accent, (dark_ui ? 0.34f : 0.26f) * item.flash), brFillHover_);
            FillRoundedRect(dc, brFillHover_.get(), slot.rc.left, slot.rc.top,
                slot.rc.right - slot.rc.left, slot.rc.bottom - slot.rc.top, theme.radius_control * scale_);
        }
        if (isPillSlot(slot)) {
            // The gliding pill already painted this row's background.
            state.selected = false;
            state.hovered = false;
            state.pressed = false;
        }
        if (slot.kind == SidebarSlot::Drive) {
            fluent::DriveSidebarItemSpec drive;
            drive.bounds = slot.rc;
            drive.name = item.label;
            drive.detail = item.detail;
            drive.glyph = item.icon_glyph;
            drive.capacity = item.used_ratio;
            drive.free_bytes = item.free_bytes;
            drive.total_bytes = item.total_bytes;
            drive.state = state;
            drive.drop_target = slot.run == vm.sidebar_drop_index;
            drive.icon_color = item.icon_color;
            const bool themed_drive = ThemedSidebarIcons(glass_style_.Workspace());
            const int drive_svg = themed_drive ? 0 : FluentSvgIdForGlyph(item.icon_glyph);
            drive.skip_glyph = themed_drive || (!IsHighContrast() && drive_svg != 0 && EnsureFluentSvg(drive_svg, true));
            painter_.DrawDriveSidebarItem(drive);
            if (themed_drive) {
                DrawThemedSidebarIcon(command_icons::Icon::Drive, painter_.DriveSidebarItemIconRect(slot.rc),
                                      theme.accent, theme);
            } else if (drive.skip_glyph) {
                DrawFluentSvg(drive_svg, painter_.DriveSidebarItemIconRect(slot.rc),
                              1.0f, nullptr, true);
            }
        } else {
            const bool heldPin = static_cast<int>(paint_k) == pin_slot;
            if (heldPin) {
                // Raised while dragging: a clearly deeper shadow + brighter card
                // than a plain selected row, so the lift reads at a glance.
                const float r = theme.radius_control * scale_;
                ComPtr<ID2D1CommandList> card;
                dc->CreateCommandList(&card);
                if (card.get()) {
                    ComPtr<ID2D1Image> prev;
                    dc->GetTarget(&prev);
                    // Record untransformed: DrawImage below applies the current
                    // transform (the held pin's lift/follow), so recording
                    // through it as well would move the card twice as far.
                    D2D1_MATRIX_3X2_F record_saved{};
                    dc->GetTransform(&record_saved);
                    dc->SetTransform(D2D1::Matrix3x2F::Identity());
                    dc->SetTarget(card.get());
                    MakeBrush(dc, ThemePackColorOr("surfaceCard", vm.dark, dark_ui ? HexColor(0x303030) : HexColor(0xFFFFFF)), brFillSelected_);
                    FillRoundedRect(dc, brFillSelected_.get(),
                        slot.rc.left + 1.0f, slot.rc.top + 1.0f,
                        slot.rc.right - slot.rc.left - 2.0f,
                        slot.rc.bottom - slot.rc.top - 2.0f, r);
                    dc->SetTarget(prev.get());
                    dc->SetTransform(record_saved);
                    card->Close();
                    ComPtr<ID2D1Effect> shadow;
                    if (SUCCEEDED(dc->CreateEffect(kShadowEffectClsid, &shadow)) && shadow.get()) {
                        shadow->SetInput(0, card.get());
                        shadow->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 8.0f * scale_);
                        shadow->SetValue(D2D1_SHADOW_PROP_COLOR,
                            D2D1::Vector4F(0.0f, 0.0f, 0.0f, dark_ui ? 0.44f : 0.28f));
                        dc->DrawImage(shadow.get(), D2D1::Point2F(0.0f, 3.0f * scale_),
                            D2D1_INTERPOLATION_MODE_LINEAR);
                    }
                    dc->DrawImage(card.get());
                    MakeBrush(dc, theme.stroke_card, brStrokeCard_);
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(slot.rc, r, r),
                        brStrokeCard_.get(), 1.0f);
                }
            }
            if (item.divider_above) {
                // 收藏夹's separator: in the gap above the row, inset like the row.
                MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
                FillRect(dc, brStrokeDivider_.get(), slot.rc.left + 10.0f * scale_,
                         std::round(slot.rc.top - 1.0f * scale_),
                         (std::max)(0.0f, slot.rc.right - slot.rc.left - 20.0f * scale_), 1.0f);
            }
            fluent::SidebarItemSpec row;
            row.bounds = slot.rc;
            row.text = item.label;
            row.ellipsize = item.starred_child || item.ellipsize;
            if (item.path == L"pulse:recycle" || item.workspace_index >= 0 || item.workspace_empty || item.detail_hint) row.detail = item.detail;
            row.glyph = item.icon_glyph;
            row.badge_text = item.badge;
            row.badge_color = item.badge_color;
            row.custom_badge_color = !item.badge.empty() && item.badge_color.a > 0.0f;
            if (item.extension_item_handle != 0 && !item.badge.empty() &&
                item.extension_badge_tone != 0 && !IsHighContrast()) {
                row.badge_color = ExtensionToneInk(item.extension_badge_tone, theme, theme.text_secondary);
                row.custom_badge_color = true;
            }
            row.state = state;
            row.badge_count = item.count;
            row.show_count = item.show_count;
            row.drop_target = slot.run == vm.sidebar_drop_index;
            row.tag_dot = item.is_tag;
            row.tag_color = item.tag_dot;
            row.status_dot = item.status_dot;
            row.status_color = item.status_color;
            row.icon_color = item.icon_color.a > 0.0f ? item.icon_color
                : (item.accent_label && !IsHighContrast() ? theme.accent : D2D1_COLOR_F{});
            row.accent_text = item.accent_label;
            row.suppress_text = item.editing;
            if (item.drop_slot && !IsHighContrast()) {
                painter_.FillRoundedRect(slot.rc, theme.radius_control * scale_, WithAlpha(theme.accent, dark_ui ? 0.16f : 0.10f));
                painter_.StrokeRoundedRect(slot.rc, theme.radius_control * scale_, WithAlpha(theme.accent, 0.55f), (std::max)(1.0f, scale_));
            }
            if (count_prev) {
                row.count_roll = count_roll;
                row.count_prev = *count_prev;
                row.count_roll_down = count_down;
            }
            // The label is the folder's 别名 (places show it): the mark follows it.
            row.alias_mark = !item.path.empty() && !item.is_tag && !item.editing &&
                             !app::AliasStore::Instance().Empty() && app::AliasStore::Instance().ShowMark() &&
                             app::AliasStore::Instance().Shown(item.path) == item.label;
            // 主题包: the row's shape in the accent; a folder as the pack's file icon.
            const command_icons::Icon themed_row = ThemedSidebarIcons(glass_style_.Workspace()) && !item.is_tag &&
                item.extension_icon_id == 0 && item.workspace_index < 0 && !item.icon_thumbnail
                ? command_icons::FromGlyph(item.icon_glyph) : command_icons::Icon::None;
            const bool themed_folder = themed_row == command_icons::Icon::Folder &&
                                       icon_theme_cache_.Covers(item.label, true);
            const int row_svg = (item.is_tag || item.extension_icon_id != 0 || themed_row != command_icons::Icon::None)
                ? 0 : FluentSvgIdForGlyph(item.icon_glyph);
            PULSE_SIDEBAR_MARK("sidebar_row_svg_begin");
            row.skip_glyph = item.extension_icon_id != 0 ||
                (!IsHighContrast() && row_svg != 0 && EnsureFluentSvg(row_svg, true));
            PULSE_SIDEBAR_MARK("sidebar_row_svg_end");
            // 网盘 roots: the program's registered icon, as Explorer's navigation pane.
            const D2D1_RECT_F row_icon_rc = painter_.SidebarItemIconRect(slot.rc, item.status_dot);
            const bool row_thumbnail = item.icon_thumbnail && !item.icon_path.empty() &&
                !item.is_tag && item.workspace_index < 0 && !(item.icon_thumbnail_attrs & FILE_ATTRIBUTE_DIRECTORY);
            ID2D1Bitmap* row_shell_icon = item.icon_path.empty() || row_thumbnail || IsHighContrast() ||
                                          themed_row != command_icons::Icon::None ? nullptr
                : icon_cache_.ExactBitmapFor(item.icon_path,
                      (std::min)(row_icon_rc.right - row_icon_rc.left, row_icon_rc.bottom - row_icon_rc.top));
            if (row_shell_icon || row_thumbnail || themed_row != command_icons::Icon::None) row.skip_glyph = true;
            const bool unpin = item.workspace_index < 0 && SidebarItemHasUnpin(item);
            const auto unpin_rc = WorkspaceUnpinRect(slot.rc, scale_);
            const auto expand_rc = SidebarExpandRect(item.workspace_index >= 0 ? D2D1::RectF(slot.rc.left, slot.rc.top, slot.rc.right, slot.rc.top + 44.0f * scale_) : slot.rc, scale_);
            // A removable row keeps its badge until hovered; then the × takes its place.
            if (item.removable && row_hot) row.badge_text = {};
            if (unpin && (!item.removable || row_hot))
                row.trailing_reserve = (std::max)(0.0f,
                    (slot.rc.right - unpin_rc.left) - 6.0f * scale_);
            else if (item.expandable)
                row.trailing_reserve = (std::max)(0.0f,
                    (slot.rc.right - (item.bar_switch ? SidebarBarSwitchRect(slot.rc, scale_) : expand_rc).left) -
                    4.0f * scale_);
            D2D1_RECT_F thumbnail_check{};
            if (item.icon_thumbnail_checkable) {
                const float right = slot.rc.right - (10.0f * scale_ + row.trailing_reserve);
                thumbnail_check = D2D1::RectF(right - 18.0f * scale_, slot.rc.top,
                    right, slot.rc.bottom);
                row.trailing_reserve += 24.0f * scale_;
            }
            if (item.drive_compact) row.trailing_reserve += 52.0f * scale_;
            if (item.workspace_index >= 0) {
                row.bounds.bottom = row.bounds.top + 44.0f * scale_;
                row.trailing_reserve = 78.0f * scale_;
                row.skip_glyph = true;
                row.suppress_text = true;
                row.badge_text = {};
            }
            PULSE_SIDEBAR_MARK("sidebar_row_text_begin");
            painter_.DrawSidebarItem(row);
            PULSE_SIDEBAR_MARK("sidebar_row_text_end");
            if (item.drive_compact && item.total_bytes > 0) {
                // v7 位置: a 44 x 4 DIP usage bar at the row's end; red once critically full.
                const float cy = std::round((slot.rc.top + slot.rc.bottom) * 0.5f);
                const D2D1_RECT_F track = D2D1::RectF(slot.rc.right - 52.0f * scale_, cy - 2.0f * scale_,
                                                      slot.rc.right - 8.0f * scale_, cy + 2.0f * scale_);
                painter_.FillRoundedRect(track, 2.0f * scale_,
                    vm.dark ? D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 0.14f} : D2D1_COLOR_F{0.0f, 0.0f, 0.0f, 0.10f});
                const float ratio = std::clamp(item.used_ratio, 0.0f, 1.0f);
                if (ratio > 0.0f) {
                    D2D1_RECT_F used = track;
                    used.right = (std::max)(track.left + 4.0f * scale_, track.left + (track.right - track.left) * ratio);
                    painter_.FillRoundedRect(used, 2.0f * scale_, item.danger ? theme.danger : theme.text_secondary);
                }
            }
            if (item.workspace_index >= 0) {
                const bool workspace_hot = row_hot || IsHovered(vm, HitTestResult::SidebarWorkspaceAction, slot.run);
                const float text_right = (std::max)(slot.rc.left + 46.0f * scale_, slot.rc.right - (workspace_hot || !item.badge.empty() ? 80.0f : 30.0f) * scale_);
                MakeBrush(dc, theme.text, brText_);
                if (!item.editing) DrawGlassTextEndEllipsis(compositor_->TextFormat(), brText_.get(), item.label,
                    slot.rc.left + 46.0f * scale_, slot.rc.top + 3.0f * scale_, text_right - slot.rc.left - 46.0f * scale_, 21.0f * scale_);
                MakeBrush(dc, theme.text_secondary, brText_);
                DrawGlassTextEndEllipsis(compositor_->SmallFormat(), brText_.get(), item.detail,
                    slot.rc.left + 46.0f * scale_, slot.rc.top + 24.0f * scale_, text_right - slot.rc.left - 46.0f * scale_, 18.0f * scale_);
                if (!workspace_hot && !item.badge.empty()) {
                    auto badge = WorkspaceActionRect(slot.rc, scale_, 0);
                    badge.right = WorkspaceActionRect(slot.rc, scale_, 1).right;
                    badge.top += 3.0f * scale_; badge.bottom -= 3.0f * scale_;
                    painter_.FillRoundedRect(badge, 5.0f * scale_, WithAlpha(theme.accent, 0.16f));
                    painter_.DrawText(item.badge, badge, compositor_->SmallFormat(), theme.accent, fluent::HorizontalAlignment::Center);
                }
                if (item.workspace_dirty) {
                    const auto drift = WorkspaceDriftRect(slot.rc, scale_);
                    const D2D1_COLOR_F warning = dark_ui ? D2D1::ColorF(0xF5C26B) : D2D1::ColorF(0x985A00);
                    const auto background = dark_ui ? WithAlpha(D2D1::ColorF(0xF5B450),0.12f)
                                                       : WithAlpha(D2D1::ColorF(0xE8A028),0.14f);
                    painter_.FillRoundedRect(drift,7.0f*scale_,IsHighContrast() ? theme.surface_card : background);
                    const float label_left=drift.left+9.0f*scale_;
                    const float label_right=WorkspaceActionRect(slot.rc,scale_,2).left-6.0f*scale_;
                    MakeBrush(dc,theme.text,brText_);
                    DrawGlassTextEndEllipsis(compositor_->SmallFormat(),brText_.get(),
                        l10n::Get(l10n::StringId::WorkspaceLayoutChanged),label_left,drift.top,
                        (std::max)(1.0f,label_right-label_left),drift.bottom-drift.top);
                    for (int action = 2; action < 4; ++action) {
                        const auto button = WorkspaceActionRect(slot.rc, scale_, action);
                        if (IsHovered(vm,HitTestResult::SidebarWorkspaceAction,slot.run,action))
                            painter_.FillRoundedRect(button,5.0f*scale_,theme.fill_hover);
                        painter_.DrawText(l10n::Get(action == 2 ? l10n::StringId::WorkspaceUpdate : l10n::StringId::WorkspaceRestore),
                            button,compositor_->SmallFormat(),IsHighContrast() ? theme.text : warning,fluent::HorizontalAlignment::Center);
                    }
                }
                const auto rgb = item.workspace_color_rgb;
                const auto ink = D2D1::ColorF(rgb);
                const auto icon = D2D1::RectF(slot.rc.left + 6.0f * scale_, slot.rc.top + 8.0f * scale_,
                                             slot.rc.left + 34.0f * scale_, slot.rc.top + 36.0f * scale_);
                MakeBrush(dc, WithAlpha(ink, 0.16f), brFillHover_);
                dc->FillRoundedRectangle(D2D1::RoundedRect(icon, 6.0f * scale_, 6.0f * scale_), brFillHover_.get());
                MakeBrush(dc, ink, brText_);
                const auto inner = D2D1::RectF(icon.left + 6.0f * scale_, icon.top + 6.0f * scale_,
                                              icon.right - 6.0f * scale_, icon.bottom - 6.0f * scale_);
                for (size_t pane = 0; pane < (std::min)(item.workspace_panes.size(), size_t{4}); ++pane) {
                    auto tile = WorkspacePreviewPaneRect(inner, item.workspace_layout, static_cast<int>(pane));
                    tile.left += 0.8f * scale_; tile.top += 0.8f * scale_;
                    tile.right -= 0.8f * scale_; tile.bottom -= 0.8f * scale_;
                    dc->FillRoundedRectangle(D2D1::RoundedRect(tile, scale_, scale_), brText_.get());
                }
                if (row_hot || IsHovered(vm, HitTestResult::SidebarWorkspaceAction, slot.run)) {
                    for (int action = 0; action < 2; ++action) {
                        const auto button = WorkspaceActionRect(slot.rc, scale_, action);
                        DrawIconText(button.left, button.top, button.right - button.left, button.bottom - button.top,
                                     action == 0 ? L"\xE8A7" : L"\xE712", action == 0 ? L"+" : L"...",
                                     theme.text_secondary, 0.7f);
                    }
                }
            }
            if (item.extension_icon_id != 0 && item.workspace_index < 0) {
                const float side = std::min(row_icon_rc.right - row_icon_rc.left, row_icon_rc.bottom - row_icon_rc.top);
                const float cx = 0.5f * (row_icon_rc.left + row_icon_rc.right);
                const float cy = 0.5f * (row_icon_rc.top + row_icon_rc.bottom);
                const D2D1_RECT_F sq = D2D1::RectF(cx - side * 0.5f, cy - side * 0.5f, cx + side * 0.5f, cy + side * 0.5f);
                const D2D1_COLOR_F ext_ink = ExtensionToneInk(item.extension_icon_tone, theme, theme.text);
                DrawExtensionIcon(dc, item.extension_icon_id, sq, ext_ink, &theme, std::max(1.0f, 1.2f * scale_));
            } else if (row_thumbnail) {
                const auto result = DrawSidebarContentThumbnail(thumbnail_cache_, dc, row_icon_rc, item, notify_hwnd_);
                if (result != PreviewDrawResult::Bitmap) {
                    if (!IsHighContrast() && row_svg && EnsureFluentSvg(row_svg, true))
                        DrawFluentSvg(row_svg, row_icon_rc, 1.0f, nullptr, true);
                    else painter_.DrawGlyph(item.icon_glyph, row_icon_rc,
                        item.icon_color.a > 0.0f ? item.icon_color : theme.text_secondary);
                }
            } else if (themed_folder && icon_theme_cache_.TryDraw(dc, command_icons::CenteredBounds(row_icon_rc, 16.0f * scale_),
                                                                  item.label, true, false, theme)) {
            } else if (themed_row != command_icons::Icon::None) {
                // One ink, as the mockup; 收藏夹 (its own row) keeps its section's gold outline star.
                const bool star = themed_row == command_icons::Icon::StarFilled || themed_row == command_icons::Icon::Star;
                DrawThemedSidebarIcon(star ? command_icons::Icon::Star : themed_row, row_icon_rc,
                                      star ? SectionTone(7, theme)
                                           : glass_style_.Workspace() ? theme.text_secondary : theme.accent, theme);
            } else if (row_shell_icon) {
                const auto size = row_shell_icon->GetPixelSize();
                const auto fitted = ContainedThumbnailRect(row_icon_rc, size.width, size.height, {}, false);
                dc->DrawBitmap(row_shell_icon, &fitted, 1.0f,
                               D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
            } else if (row.skip_glyph && item.workspace_index < 0) {
                DrawFluentSvg(row_svg, row_icon_rc, 1.0f, nullptr, true);
            }
            if (item.icon_thumbnail_checkable)
                DrawSidebarThumbnailCheck(painter_, thumbnail_check, item, notify_hwnd_);
            if (item.editing) {
                // In-place tag rename: give the hosted edit a real TextField
                // frame. Geometry must match TagRenameCell in app_main.cpp.
                D2D1_RECT_F cell = slot.rc;
                cell.left += (item.workspace_index >= 0 ? 46.0f : 34.0f) * scale_;
                cell.right -= (item.workspace_index >= 0 ? 28.0f : 38.0f) * scale_;
                cell.top += 2.0f * scale_;
                cell.bottom = item.workspace_index >= 0 ? cell.top + 24.0f * scale_ : cell.bottom - 2.0f * scale_;
                if (cell.right > cell.left && cell.bottom > cell.top) {
                    fluent::ControlState field;
                    field.focused = true;
                    painter_.DrawTextFieldFrame(cell, field);
                }
            }
            if (unpin && (item.tab_row || item.removable)) {
                // Tab rows: close button, shown on hover and on the active tab;
                // removable rows (the picker's 常用): the same × on hover.
                const bool close_hot = IsHovered(vm, HitTestResult::SidebarItemAction, slot.run);
                if (row_hot || item.tab_active) {
                    if (close_hot && !glass_style_.Widget(GlassWidget::Quiet, unpin_rc, {.hovered = true})) {
                        MakeBrush(dc, theme.fill_hover, brFillHover_);
                        FillRoundedRect(dc, brFillHover_.get(), unpin_rc.left, unpin_rc.top,
                            unpin_rc.right - unpin_rc.left, unpin_rc.bottom - unpin_rc.top,
                            4.0f * scale_);
                    }
                    DrawIconText(unpin_rc.left, unpin_rc.top,
                        unpin_rc.right - unpin_rc.left, unpin_rc.bottom - unpin_rc.top,
                        kIconCloseSmall, L"x", close_hot ? theme.text : theme.text_secondary, 0.62f);
                }
            } else if (unpin) {
                const bool unpin_hot = IsHovered(vm, HitTestResult::SidebarItemAction, slot.run);
                if (unpin_hot && !glass_style_.Widget(GlassWidget::Quiet, unpin_rc, {.hovered = true})) {
                    MakeBrush(dc, WithAlpha(theme.accent, dark_ui ? 0.22f : 0.16f), brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), unpin_rc.left, unpin_rc.top,
                        unpin_rc.right - unpin_rc.left, unpin_rc.bottom - unpin_rc.top,
                        4.0f * scale_);
                }
                DrawIconText(unpin_rc.left, unpin_rc.top,
                    unpin_rc.right - unpin_rc.left, unpin_rc.bottom - unpin_rc.top,
                             kIconPinFilled, L"P", unpin_hot ? theme.accent_hover : theme.accent, 0.72f);
            } else if (item.expandable) {
                if (item.bar_switch && row_hot) {
                    // 收藏夹 root: 改成横向收藏栏 (the same switch as Ctrl+Shift+B).
                    const D2D1_RECT_F sw = SidebarBarSwitchRect(slot.rc, scale_);
                    const bool switch_hot = IsHovered(vm, HitTestResult::SidebarBarSwitch, slot.run);
                    if (switch_hot && !glass_style_.Widget(GlassWidget::Quiet, sw, {.hovered = true})) {
                        MakeBrush(dc, theme.fill_hover, brFillHover_);
                        FillRoundedRect(dc, brFillHover_.get(), sw.left, sw.top, sw.right - sw.left,
                                        sw.bottom - sw.top, 4.0f * scale_);
                    }
                    DrawIconText(sw.left, sw.top, sw.right - sw.left, sw.bottom - sw.top,
                                 command_icons::kGlyphTopBar, L"", switch_hot ? theme.accent : theme.text_secondary,
                                 0.68f);
                }
                const bool expand_hot = IsHovered(vm, HitTestResult::SidebarItemExpand, slot.run);
                if (expand_hot && !glass_style_.Widget(GlassWidget::Quiet, expand_rc, {.hovered = true})) {
                    MakeBrush(dc, theme.fill_hover, brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), expand_rc.left, expand_rc.top,
                        expand_rc.right - expand_rc.left, expand_rc.bottom - expand_rc.top,
                        4.0f * scale_);
                }
                // The chevron turns (Snappy) instead of swapping glyphs.
                const std::wstring chevron_key = item.extension_item_handle != 0
                    ? (L"ext|" + std::to_wstring(item.extension_item_handle))
                    : (std::to_wstring(slot.group) + L"|" + item.path);
                const float angle = IsHighContrast() ? (item.expanded ? 90.0f : 0.0f)
                    : ChevronAngle(sm, chevron_key, item.expanded,
                                   motion_now_, sidebar_moving);
                if (angle <= 0.01f || angle >= 89.99f) {
                    DrawIconText(expand_rc.left, expand_rc.top,
                        expand_rc.right - expand_rc.left, expand_rc.bottom - expand_rc.top,
                        item.expanded ? kIconChevronDown : kIconChevronRight,
                        item.expanded ? L"v" : L">", theme.text_secondary, 0.68f);
                } else {
                    D2D1_MATRIX_3X2_F saved{};
                    dc->GetTransform(&saved);
                    const D2D1_POINT_2F center = D2D1::Point2F((expand_rc.left + expand_rc.right) * 0.5f,
                                                               (expand_rc.top + expand_rc.bottom) * 0.5f);
                    dc->SetTransform(D2D1::Matrix3x2F::Rotation(angle, center) * saved);
                    DrawIconText(expand_rc.left, expand_rc.top,
                        expand_rc.right - expand_rc.left, expand_rc.bottom - expand_rc.top,
                        kIconChevronRight, L">", theme.text_secondary, 0.68f);
                    dc->SetTransform(saved);
                }
            }
        }
    }

    // Insertion lines for the two reorders: the dragged section and the dragged
    // quick-access pin share one indicator.
    if (vm.sidebar_group_gap_line_y > 0.0f || vm.sidebar_pin_gap_line_y > 0.0f) {
        MakeBrush(dc, theme.accent, brAccent_);
        if (vm.sidebar_group_gap_line_y > 0.0f)
            DrawSidebarInsertionLine(dc, brAccent_.get(), sb, scale_,
                                     vm.sidebar_group_gap_line_y);
        if (vm.sidebar_pin_gap_line_y > 0.0f && pin_slot < 0)
            DrawSidebarInsertionLine(dc, brAccent_.get(), sb, scale_,
                                     vm.sidebar_pin_gap_line_y);
    }

    const SidebarSlot* preview_slot = nullptr;
    if (!compact) {
        for (const auto& candidate : slots) {
            if (candidate.group < 0 || candidate.item < 0) continue;
            const auto& entry = vm.sidebar[candidate.group].items[candidate.item];
            if (entry.workspace_index >= 0 && IsHovered(vm, HitTestResult::SidebarItem, candidate.run)) {
                preview_slot = &candidate;
                break;
            }
        }
    }
    if (!preview_slot) {
        sm.workspace_preview_path.clear();
        sm.workspace_preview_start = 0;
    } else {
        const auto& entry = vm.sidebar[preview_slot->group].items[preview_slot->item];
        if (sm.workspace_preview_path != entry.path) {
            sm.workspace_preview_path = entry.path;
            sm.workspace_preview_start = motion_now_;
        }
        if (motion_now_ - sm.workspace_preview_start < 500) {
            RequestMotionFrame();
        }
        // The card opens toward the panes: right of a left sidebar, left of a right one.
        const float edge = SidebarOnRight() ? sb_clip.left : sb.right;
        sm.workspace_preview_anchor = D2D1::RectF(edge, preview_slot->rc.top, edge, sb.bottom);
    }


    pop_content();
    apply_band(sb);
    if (favorites.bar.enabled && favorites.clip.bottom > favorites.clip.top) {
        dc->PushAxisAlignedClip(favorites.clip, D2D1_ANTIALIAS_MODE_ALIASED);
        painter_.DrawScrollbar(favorites.bar);
        dc->PopAxisAlignedClip();
    }
    painter_.DrawScrollbar(SidebarScrollbarSpec(vm, sb, scale_, SidebarOnRight()));
    if (label_layer) dc->PopLayer();
    dc->PopAxisAlignedClip();
}

void MainRenderer::DrawWorkspacePreview(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& base_theme) {
    const auto& sm = SidebarMotionFor(this);
    if (sm.workspace_preview_path.empty() || motion_now_ - sm.workspace_preview_start < 500) return;
    const SidebarItem* entry = nullptr;
    for (const auto& group : vm.sidebar) for (const auto& item : group.items)
        if (item.workspace_index >= 0 && item.path == sm.workspace_preview_path) entry = &item;
    if (!entry) return;
    float left = sm.workspace_preview_anchor.left + 8.0f * scale_;
    float right = (std::min)(rect.right - 8.0f * scale_, left + 280.0f * scale_);
    if (SidebarOnRight()) {
        right = sm.workspace_preview_anchor.left - 8.0f * scale_;
        left = (std::max)(rect.left + 8.0f * scale_, right - 280.0f * scale_);
    }
    if (right - left < 120.0f * scale_) return;
    const float height = 210.0f * scale_;
    const float top = (std::max)(rect.top + 8.0f * scale_, (std::min)(sm.workspace_preview_anchor.top, rect.bottom - height - 8.0f * scale_));
    const auto card = D2D1::RectF(left, top, right, top + height);
    auto theme = base_theme;
    if (!DrawInFrameFlyout(card, 8.0f * scale_, theme)) {
        painter_.FillRoundedRect(card, 8.0f * scale_, BlendOver(theme.surface_flyout, theme.bg));
        painter_.StrokeRoundedRect(card, 8.0f * scale_, theme.stroke_card);
    }
    painter_.DrawText(entry->label, D2D1::RectF(left + 12.0f * scale_, top + 8.0f * scale_, right - 12.0f * scale_, top + 32.0f * scale_), compositor_->TextFormat(), theme.text);
    painter_.DrawText(pulse::path::FriendlyPathText(entry->workspace_root), D2D1::RectF(left + 12.0f * scale_, top + 32.0f * scale_, right - 12.0f * scale_, top + 54.0f * scale_), compositor_->SmallFormat(), theme.text_secondary);
    const auto inner = D2D1::RectF(left + 12.0f * scale_, top + 62.0f * scale_, right - 12.0f * scale_, top + 172.0f * scale_);
    for (size_t i = 0; i < (std::min)(entry->workspace_panes.size(), size_t{4}); ++i) {
        auto cell = WorkspacePreviewPaneRect(inner, entry->workspace_layout, static_cast<int>(i));
        cell.right -= 3.0f * scale_; cell.bottom -= 3.0f * scale_;
        painter_.FillRoundedRect(cell, 4.0f * scale_, WithAlpha(theme.accent, 0.10f));
        auto name = entry->workspace_panes[i];
        while (name.size() > 3 && (name.back() == L'\\' || name.back() == L'/')) name.pop_back();
        const auto slash = name.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash + 1 < name.size()) name.erase(0, slash + 1);
        const auto label = std::to_wstring(i + 1) + L"  " + name;
        const auto title = D2D1::RectF(cell.left + 6.0f * scale_, cell.top + 4.0f * scale_, cell.right - 6.0f * scale_, cell.top + 22.0f * scale_);
        painter_.DrawText(label, title, compositor_->SmallFormat(), theme.text);
        for (int line = 0; line < 3; ++line) {
            const float y = cell.top + (30.0f + line * 12.0f) * scale_;
            if (y + 3.0f * scale_ >= cell.bottom - 5.0f * scale_) break;
            painter_.FillRoundedRect(D2D1::RectF(cell.left + 8.0f * scale_, y,
                cell.right - (line == 2 ? 28.0f : 12.0f) * scale_, y + 3.0f * scale_),
                1.5f * scale_, WithAlpha(theme.text_secondary, 0.20f));
        }
    }
    wchar_t count[64]{};
    swprintf_s(count, l10n::Get(l10n::StringId::WorkspacePanes).c_str(), static_cast<int>(entry->workspace_panes.size()));
    const app::KeyChord workspace_key{app::kKeyCtrl | app::kKeyAlt,
        static_cast<uint16_t>('1' + entry->workspace_index)};
    const bool has_shortcut = entry->workspace_index >= 0 && entry->workspace_index < 9 &&
        app::WorkspaceShortcutIndex(app::ActiveKeymap(), workspace_key) == entry->workspace_index;
    const auto footer = std::wstring(count) + (has_shortcut ? L"    " + app::FormatChord(workspace_key) : L"");
    painter_.DrawText(footer, D2D1::RectF(left + 12.0f * scale_, top + 180.0f * scale_, right - 12.0f * scale_, top + 202.0f * scale_), compositor_->SmallFormat(), theme.text_secondary);
}

void MainRenderer::LaunchStarFlight(float x, float y) {
    if (!motion::SystemAnimationsEnabled()) return;
    SidebarMotion& sm = SidebarMotionFor(this);
    sm.star_from = D2D1::Point2F(x, y);
    sm.star_start = motion::NowMs();
    sm.star_landed = false;
    RequestMotionFrame();
}

// Motion v2 "star": the star arcs from where it was clicked into the sidebar's
// 已加星标 row with a short spark trail, bursts there, and the row gulps.
void MainRenderer::DrawStarFlight(const Theme& theme) {
    SidebarMotion& sm = SidebarMotionFor(this);
    if (!sm.star_start || !compositor_ || !compositor_->Dc()) return;
    ID2D1DeviceContext* dc = compositor_->Dc();
    constexpr float kFlightMs = 560.0f;
    constexpr float kBurstMs = 360.0f;
    const uint64_t now = motion::NowMs();
    const float t = static_cast<float>(now - sm.star_start);
    if (t >= kFlightMs + kBurstMs) {
        sm.star_start = 0;
        return;
    }
    D2D1_POINT_2F to = D2D1::Point2F(28.0f * scale_, 96.0f * scale_);
    if (sm.star_dest_epoch == sm.count_epoch && sm.star_dest.right > sm.star_dest.left)
        to = D2D1::Point2F(sm.star_dest.left + 22.0f * scale_,
                           (sm.star_dest.top + sm.star_dest.bottom) * 0.5f);
    const D2D1_POINT_2F from = sm.star_from;
    const float dist = std::hypot(to.x - from.x, to.y - from.y);
    // Arc over the content, its apex kept inside the window (16 dip down):
    // the curve's peak is (from + 2*ctrl + to) / 4.
    const float apex_floor = (4.0f * 16.0f * scale_ - from.y - to.y) * 0.5f;
    const D2D1_POINT_2F ctrl = D2D1::Point2F((from.x + to.x) * 0.5f,
        (std::max)(apex_floor, (std::min)(from.y, to.y) - (std::max)(60.0f * scale_, dist * 0.22f)));
    auto at = [&](float e) {
        const float v = 1.0f - e;
        return D2D1::Point2F(v * v * from.x + 2.0f * v * e * ctrl.x + e * e * to.x,
                             v * v * from.y + 2.0f * v * e * ctrl.y + e * e * to.y);
    };
    auto ease = [](float u) {
        u = std::clamp(u, 0.0f, 1.0f);
        return u < 0.5f ? 4.0f * u * u * u : 1.0f - std::pow(-2.0f * u + 2.0f, 3.0f) * 0.5f;
    };
    D2D1_MATRIX_3X2_F saved{};
    dc->GetTransform(&saved);
    if (t < kFlightMs) {
        const float e = ease(t / kFlightMs);
        // Spark trail: a few dots sampled behind the star, smaller and fainter.
        for (int k = 1; k <= 5; ++k) {
            const float ek = e - 0.045f * static_cast<float>(k);
            if (ek <= 0.0f) break;
            const D2D1_POINT_2F q = at(ek);
            const float fade = 1.0f - static_cast<float>(k) / 6.0f;
            MakeBrush(dc, WithAlpha(theme.accent, 0.55f * fade), brAccent_);
            const float r = (2.4f * fade + 0.6f) * scale_;
            dc->FillEllipse(D2D1::Ellipse(q, r, r), brAccent_.get());
        }
        const D2D1_POINT_2F p = at(e);
        const float size = 18.0f * scale_ * (1.0f + 0.45f * std::sin(3.14159265f * e) - 0.25f * e);
        dc->SetTransform(D2D1::Matrix3x2F::Rotation(300.0f * e, p) * saved);
        DrawIconText(p.x - size * 0.5f, p.y - size * 0.5f, size, size, L"\xE735", L"*",
                     theme.accent, 1.0f);
        dc->SetTransform(saved);
    } else {
        if (!sm.star_landed) {
            sm.star_landed = true;
            // The row takes the star in: replay its gulp now that it lands.
            auto found = sm.counts.find(L"pulse:starred");
            if (found != sm.counts.end()) {
                if (found->second.prev.empty()) found->second.prev = found->second.last;
                found->second.start = now;
            }
        }
        const float b = std::clamp((t - kFlightMs) / kBurstMs, 0.0f, 1.0f);
        const float out = 1.0f - (1.0f - b) * (1.0f - b) * (1.0f - b);
        for (int k = 0; k < 8; ++k) {
            const float a = 6.2831853f * static_cast<float>(k) / 8.0f + 0.3f;
            const float rr = (5.0f + 15.0f * out) * scale_;
            const D2D1_POINT_2F q = D2D1::Point2F(to.x + std::cos(a) * rr, to.y + std::sin(a) * rr);
            MakeBrush(dc, WithAlpha(theme.accent, 0.8f * (1.0f - b)), brAccent_);
            const float r = 2.2f * (1.0f - b * 0.7f) * scale_;
            dc->FillEllipse(D2D1::Ellipse(q, r, r), brAccent_.get());
        }
        MakeBrush(dc, WithAlpha(theme.accent, 0.45f * (1.0f - b)), brAccent_);
        const float ring = (6.0f + 14.0f * out) * scale_;
        dc->DrawEllipse(D2D1::Ellipse(to, ring, ring), brAccent_.get(), 1.4f * scale_);
    }
    RequestMotionFrame();
}

void MainRenderer::DrawTrayDeck(const WindowViewModel& vm, const D2D1_RECT_F& panel_rc,
                                const Theme& theme) {
    if (!compositor_ || !compositor_->Dc()) return;
    ID2D1DeviceContext* dc = compositor_->Dc();
    IDWriteFactory2* factory = compositor_->DwriteFactory();
    const TrayDeckView& deck = vm.tray_deck;
    const bool hc = IsHighContrast();
    const bool dark_ui = ThemeIsDark(theme);

    if (tray_formats_scale_ != scale_ || !tray_name_format_.get() || !tray_folder_format_.get()) {
        tray_name_format_.reset();
        tray_folder_format_.reset();
        typography::CreateTextFormat(factory,
            {typography::FontRole::Text, 13.0f * scale_, DWRITE_FONT_WEIGHT_SEMI_BOLD},
            &tray_name_format_);
        typography::CreateTextFormat(factory,
            {typography::FontRole::Text, 11.0f * scale_, DWRITE_FONT_WEIGHT_NORMAL},
            &tray_folder_format_);
        for (IDWriteTextFormat* f : {tray_name_format_.get(), tray_folder_format_.get()})
            if (f) f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        tray_formats_scale_ = scale_;
    }
    IDWriteTextFormat* nameFmt = tray_name_format_.get() ? tray_name_format_.get()
                                                         : compositor_->TextFormat();
    IDWriteTextFormat* subFmt = compositor_->SmallFormat();
    IDWriteTextFormat* folderFmt = tray_folder_format_.get() ? tray_folder_format_.get()
                                                             : compositor_->SmallFormat();
    ComPtr<ID2D1Factory> d2dFactory;
    dc->GetFactory(&d2dFactory);

    // Local brushes only: member brushes are reused by later drawing code.
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(theme.text, &br);
    if (!br.get()) return;
    auto color = [&](const D2D1_COLOR_F& c, float alpha = 1.0f) -> ID2D1SolidColorBrush* {
        D2D1_COLOR_F v = c;
        v.a *= alpha;
        br->SetColor(v);
        return br.get();
    };
    auto rgba = [](uint32_t rgb, float a) {
        return D2D1::ColorF(rgb, a);
    };

    // -------------------------------------------------------------------
    // Empty state: dashed outline + hint, fading in as exiting cards leave.
    // -------------------------------------------------------------------
    float ghost_alpha = 0.0f;
    for (const auto& c : deck.cards)
        if (c.ghost) ghost_alpha = std::max(ghost_alpha, std::clamp(c.opacity, 0.0f, 1.0f));
    if (deck.live_count == 0) {
        const float a = 1.0f - ghost_alpha;
        if (a > 0.01f) {
            const D2D1_RECT_F box = D2D1::RectF(panel_rc.left + 10.0f * scale_,
                panel_rc.top + 36.0f * scale_, panel_rc.right - 10.0f * scale_,
                panel_rc.bottom - 10.0f * scale_);
            if (box.bottom - box.top > 24.0f * scale_) {
                ComPtr<ID2D1StrokeStyle> dash;
                if (d2dFactory.get()) {
                    const float dashes[] = {4.0f, 3.0f};
                    d2dFactory->CreateStrokeStyle(D2D1::StrokeStyleProperties(
                        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                        D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f),
                        dashes, 2, &dash);
                }
                const D2D1_COLOR_F edge = vm.tray_drop ? theme.accent
                    : (dark_ui ? rgba(0x8CA0BE, 0.35f) : rgba(0x506482, 0.30f));
                dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(box.left + 0.75f,
                    box.top + 0.75f, box.right - 0.75f, box.bottom - 0.75f),
                    12.0f * scale_, 12.0f * scale_), color(edge, a), 1.5f * scale_, dash.get());
                const float mid = (box.top + box.bottom) * 0.5f;
                D2D1_COLOR_F t1 = theme.text_secondary; t1.a *= a;
                D2D1_COLOR_F t2 = theme.text_secondary; t2.a *= 0.75f * a;
                painter_.DrawText(pulse::l10n::Get(pulse::l10n::StringId::StagingTrayEmpty),
                    D2D1::RectF(box.left + 8.0f * scale_, mid - 20.0f * scale_,
                                box.right - 8.0f * scale_, mid),
                    compositor_->TextFormat(), t1, fluent::HorizontalAlignment::Center);
                painter_.DrawText(pulse::l10n::Get(pulse::l10n::StringId::StagingTrayHelper),
                    D2D1::RectF(box.left + 8.0f * scale_, mid + 1.0f * scale_,
                                box.right - 8.0f * scale_, mid + 19.0f * scale_),
                    compositor_->SmallFormat(), t2, fluent::HorizontalAlignment::Center);
            }
        }
    }
    if (deck.cards.empty() && deck.puffs.empty()) return;

    const TrayStackGeom g = TrayStackGeometry(panel_rc, scale_, deck.thumb_dip);
    const float cw = g.card.right - g.card.left;
    const float ch = g.card.bottom - g.card.top;
    const float pad = 10.0f * scale_;
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);

    const D2D1_COLOR_F cardFill = hc ? theme.surface_flyout
                                : painter_.GlassMode() ? theme.fill_input
                                : dark_ui ? rgba(0x1D2635, 1.0f) : rgba(0xFFFFFF, 1.0f);
    const D2D1_COLOR_F cardEdge = hc ? theme.text
                                : painter_.GlassMode() ? theme.stroke_card
                                : dark_ui ? rgba(0xFFFFFF, 0.07f) : rgba(0x000000, 0.06f);
    const D2D1_COLOR_F nameColor = dark_ui ? rgba(0xEEF3F9, 1.0f) : rgba(0x1B1F24, 1.0f);
    const D2D1_COLOR_F subColor = dark_ui ? rgba(0x9FB0C4, 1.0f) : rgba(0x5B6675, 1.0f);
    const D2D1_COLOR_F folderColor = dark_ui ? rgba(0x71829A, 1.0f) : rgba(0x8A95A3, 1.0f);
    const std::wstring moveLabel = pulse::l10n::Get(pulse::l10n::StringId::TrayIntentMove);
    const std::wstring copyLabel = pulse::l10n::Get(pulse::l10n::StringId::TrayIntentCopy);

    auto draw_card = [&](const TrayCardView& card, bool is_top) {
        const TrayCardPose pose = TrayCardPoseOf(g, card, deck.spread);
        if (pose.opacity <= 0.005f) return;
        dc->SetTransform(pose.m * old);
        const bool layered = pose.opacity < 0.995f;
        if (layered) {
            dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr,
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), pose.opacity),
                nullptr);
        }
        const D2D1_RECT_F rc = g.card;
        // Soft shadow: a few widening translucent layers below the card.
        if (!hc) {
            const float base = dark_ui ? 0.11f : 0.05f;
            for (int k = 3; k >= 1; --k) {
                const float grow = static_cast<float>(k) * 1.6f * scale_;
                const float drop = (2.0f + 1.5f * static_cast<float>(k)) * scale_;
                FillRoundedRect(dc, color(rgba(0x000000, base * (1.0f - 0.22f * (k - 1)))),
                    rc.left - grow, rc.top - grow + drop, cw + grow * 2.0f, ch + grow * 2.0f,
                    g.radius + grow);
            }
        }
        FillRoundedRect(dc, color(cardFill), rc.left, rc.top, cw, ch, g.radius);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.left + 0.5f, rc.top + 0.5f,
            rc.right - 0.5f, rc.bottom - 0.5f), g.radius, g.radius), color(cardEdge), 1.0f);

        // Thumbnail tile.
        const float tr = 9.0f * scale_;
        const D2D1_RECT_F thumb = D2D1::RectF(rc.left + pad, (rc.top + rc.bottom - g.thumb) * 0.5f,
            rc.left + pad + g.thumb, (rc.top + rc.bottom + g.thumb) * 0.5f);
        const std::wstring chip = TypeChipLabel(card.name, card.is_dir);
        const uint32_t tint = card.is_dir ? 0xF5B942u : TypeChipRgb(chip);
        ComPtr<ID2D1RoundedRectangleGeometry> clip;
        if (d2dFactory.get())
            d2dFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(thumb, tr, tr), &clip);
        if (clip.get()) {
            dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip.get(),
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), nullptr);
        }
        FillRoundedRect(dc, color(rgba(tint, dark_ui ? 0.16f : 0.12f)), thumb.left, thumb.top,
                        g.thumb, g.thumb, tr);
        const bool drewThumbnail = !card.missing && !card.is_dir &&
            thumbnail_cache_.Draw(dc, thumb, card.path, card.attrs,
                static_cast<uint32_t>(std::clamp(std::lround(g.thumb), 32l, 256l)),
                0, 0, 0, 1.0f) == PreviewDrawResult::Bitmap;
        if (!drewThumbnail) {
            const float icon = std::round(g.thumb * 0.72f);
            if (ID2D1Bitmap* bitmap = icon_cache_.BitmapFor(card.missing ? L"" : card.path,
                    card.name, card.is_dir, card.attrs, icon)) {
                const float ix = (thumb.left + thumb.right - icon) * 0.5f;
                const float iy = (thumb.top + thumb.bottom - icon) * 0.5f;
                const D2D1_RECT_F dest = D2D1::RectF(ix, iy, ix + icon, iy + icon);
                dc->DrawBitmap(bitmap, &dest, card.missing ? 0.45f : 1.0f,
                               D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
            }
        }
        if (clip.get()) dc->PopLayer();

        // Text block: name (+ cut marker), size · type, folder.
        const float tx = thumb.right + pad;
        const float reserve = is_top ? 20.0f * scale_ * std::clamp(card.hover, 0.0f, 1.0f) : 0.0f;
        const float tw = std::max(0.0f, rc.right - pad - reserve - tx);
        const float lineName = 18.0f * scale_, lineSub = 16.0f * scale_, lineDir = 15.0f * scale_;
        float ty = (rc.top + rc.bottom) * 0.5f - (lineName + lineSub + lineDir) * 0.5f;
        const float nameW = tw;
        DrawTextEndEllipsis(compositor_, nameFmt,
            color(card.missing ? theme.text_disabled : nameColor), card.name, tx, ty, nameW, lineName);
        // Intent chip (bottom-right): what release does with this card's
        // batch. Orange = move, neutral = copy; clickable on the top card.
        const D2D1_RECT_F chipRc = TrayIntentRect(g);
        if (card.batch >= 0) {
            const std::wstring& chipLabel = card.cut ? moveLabel : copyLabel;
            const bool chipHot = is_top &&
                vm.hover_region == static_cast<int>(HitTestResult::TrayIntent);
            const float bw = chipRc.right - chipRc.left, bh = chipRc.bottom - chipRc.top;
            const D2D1_COLOR_F chipFill = card.cut
                ? (dark_ui ? rgba(0xFFAA3C, chipHot ? 0.30f : 0.18f)
                           : rgba(0xD67800, chipHot ? 0.22f : 0.12f))
                : (dark_ui ? rgba(0xFFFFFF, chipHot ? 0.16f : 0.08f)
                           : rgba(0x000000, chipHot ? 0.10f : 0.05f));
            FillRoundedRect(dc, color(chipFill), chipRc.left, chipRc.top, bw, bh, bh * 0.5f);
            if (is_top && card.hover > 0.01f && !hc) {
                D2D1_COLOR_F edge = card.cut ? (dark_ui ? rgba(0xFFB454, 0.55f) : rgba(0xB25E00, 0.45f))
                                             : theme.text_secondary;
                edge.a *= 0.6f * std::clamp(card.hover, 0.0f, 1.0f);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(chipRc.left + 0.5f,
                    chipRc.top + 0.5f, chipRc.right - 0.5f, chipRc.bottom - 0.5f),
                    bh * 0.5f, bh * 0.5f), color(edge), 1.0f);
            }
            ComPtr<IDWriteTextLayout> bl;
            if (factory && SUCCEEDED(factory->CreateTextLayout(chipLabel.c_str(),
                    static_cast<UINT32>(chipLabel.size()), folderFmt, bw, bh, &bl)) && bl.get()) {
                bl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                bl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                bl->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, {0, static_cast<UINT32>(chipLabel.size())});
                compositor_->DrawTextLayout(D2D1::Point2F(chipRc.left, chipRc.top), bl.get(),
                    color(card.cut ? (dark_ui ? rgba(0xFFB454, 1.0f) : rgba(0xB25E00, 1.0f))
                                   : theme.text_secondary));
            }
        }
        ty += lineName;
        std::wstring sub;
        if (!card.is_dir && card.size > 0)
            sub = pulse::format::ByteSize(card.size, true) + L" \xB7 ";
        sub += FormatListType(card.name, card.is_dir);
        DrawTextEndEllipsis(compositor_, subFmt, color(subColor), sub, tx, ty, tw, lineSub);
        ty += lineSub;
        if (!card.folder.empty() && factory) {
            auto measure = [&](const std::wstring& s) { return MeasureTextWidth(factory, folderFmt, s); };
            // The last line shares its row with the intent chip.
            const float dirW = card.batch >= 0
                ? std::max(0.0f, std::min(tw, chipRc.left - 6.0f * scale_ - tx)) : tw;
            const auto [head, last] = MiddleEllipsisPath(card.folder, dirW, measure);
            DrawTextEndEllipsis(compositor_, folderFmt, color(folderColor), head + last,
                                tx, ty, dirW, lineDir);
        }

        // Peeking layers read as "further away": dim them.
        if (pose.dim > 0.001f && !hc) {
            FillRoundedRect(dc, color(rgba(0x000000, pose.dim * (dark_ui ? 0.22f : 0.035f))),
                            rc.left, rc.top, cw, ch, g.radius);
        }

        // Close badge on the hovered top card.
        if (is_top && card.hover > 0.01f) {
            const float h = std::clamp(card.hover, 0.0f, 1.0f);
            const D2D1_POINT_2F c = TrayCloseCentre(g);
            const float r = 10.0f * scale_;
            const bool hot = vm.hover_region == static_cast<int>(HitTestResult::TrayItemRemove);
            const D2D1_COLOR_F fill = hot ? theme.danger
                : (dark_ui ? rgba(0xFFFFFF, 0.09f) : rgba(0x000000, 0.06f));
            dc->FillEllipse(D2D1::Ellipse(c, r, r), color(fill, h));
            D2D1_COLOR_F glyph = hot ? HexColor(0xFFFFFF) : theme.text_secondary;
            glyph.a *= h;
            DrawIconText(c.x - r, c.y - r, r * 2.0f, r * 2.0f, kIconCloseSmall, L"x", glyph, 0.55f);
        }
        if (layered) dc->PopLayer();
        dc->SetTransform(old);
    };

    if (deck.comparing) {
        // Two staged files side by side: where / modified / size / content.
        const TrayCompareGeom cg = TrayCompareGeometry(panel_rc, scale_, deck.thumb_dip);
        const TrayCompareView& cv = deck.compare;
        dc->FillRoundedRectangle(D2D1::RoundedRect(cg.box, g.radius, g.radius), color(cardFill));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(cg.box, g.radius, g.radius), color(cardEdge),
                                 1.0f);
        auto fit = [&](const std::wstring& t, const D2D1_RECT_F& rc, IDWriteTextFormat* f) {
            if (!factory) return t;
            return FitEndEllipsis(t, std::max(0.0f, rc.right - rc.left),
                [&](const std::wstring& x) { return MeasureTextWidth(factory, f, x); });
        };
        using TrayStr = pulse::l10n::StringId;
        const TrayStr labels[4] = {TrayStr::TrayCmpLocation, TrayStr::TrayCmpModified, TrayStr::TrayCmpSize,
                               TrayStr::TrayCmpContent};
        for (int row = 1; row <= 4; ++row) {
            const D2D1_RECT_F rc = TrayCompareCell(cg, row, -1);
            painter_.DrawText(fit(pulse::l10n::Get(labels[row - 1]), rc, subFmt), rc, subFmt,
                              folderColor);
        }
        const std::wstring newer = L" \x2191"; // later mtime (2 s tolerance)
        for (int c = 0; c < 2; ++c) {
            D2D1_RECT_F rc = TrayCompareCell(cg, 0, c);
            painter_.DrawText(fit(cv.name[c], rc, nameFmt), rc, nameFmt, nameColor);
            rc = TrayCompareCell(cg, 1, c);
            painter_.DrawText(fit(cv.where[c], rc, subFmt), rc, subFmt, subColor);
            rc = TrayCompareCell(cg, 2, c);
            const bool is_newer = cv.newer == c;
            painter_.DrawText(fit(is_newer ? cv.time[c] + newer : cv.time[c], rc, subFmt), rc,
                              subFmt, is_newer ? theme.accent
                                               : (cv.newer >= 0 ? folderColor : subColor));
            rc = TrayCompareCell(cg, 3, c);
            painter_.DrawText(fit(cv.size[c], rc, subFmt), rc, subFmt,
                              cv.size_differs ? nameColor : subColor);
        }
        const D2D1_RECT_F crc = TrayCompareCell(cg, 4, 2);
        std::wstring ctext;
        D2D1_COLOR_F ccol = subColor;
        switch (cv.content) {
        case 0: {
            ctext = pulse::l10n::Get(TrayStr::TrayCmpCheck);
            ccol = theme.accent;
            if (vm.hover_region == static_cast<int>(HitTestResult::TrayCompare) &&
                vm.hover_control_index == 1) {
                painter_.FillRoundedRect(crc, 6.0f * scale_, theme.fill_hover);
            }
            break;
        }
        case 1: ctext = pulse::l10n::Get(TrayStr::TrayCmpChecking); break;
        case 2: ctext = pulse::l10n::Get(TrayStr::TrayCmpSame); ccol = theme.accent; break;
        case 3: {
            if (cv.text == 1) {
                ctext = pulse::l10n::Get(TrayStr::TrayCmpViewDiff);
                ccol = theme.accent;
                if (vm.hover_region == static_cast<int>(HitTestResult::TrayCompare) &&
                    vm.hover_control_index == 2)
                    painter_.FillRoundedRect(crc, 6.0f * scale_, theme.fill_hover);
            } else {
                ctext = pulse::l10n::Get(cv.text == 0 ? TrayStr::TrayCmpBinary
                                                      : TrayStr::TrayCmpDifferent);
                ccol = theme.danger;
            }
            break;
        }
        default: ctext = pulse::l10n::Get(TrayStr::TrayCmpFailed); break;
        }
        D2D1_RECT_F ctr = crc;
        ctr.left += 4.0f * scale_;
        painter_.DrawText(fit(ctext, ctr, subFmt), ctr, subFmt, ccol);
    } else {
        const std::vector<int> order = TrayCardPaintOrder(deck);
        for (const int idx : order) {
            const TrayCardView& card = deck.cards[static_cast<size_t>(idx)];
            draw_card(card, !card.ghost && idx == 0);
        }
    }

    // Dismiss smoke: radial puffs drifting out of the × badge.
    if (!deck.puffs.empty() && !hc) {
        const D2D1_POINT_2F anchor = TrayCloseCentre(g);
        const D2D1_COLOR_F inner = dark_ui ? rgba(0xFFFFFF, 1.0f) : rgba(0xE3E8EF, 1.0f);
        const D2D1_COLOR_F outer = dark_ui ? rgba(0xD8DEE8, 1.0f) : rgba(0xC3CCD8, 1.0f);
        D2D1_GRADIENT_STOP stops[] = {
            {0.0f, inner}, {0.55f, outer},
            {0.72f, D2D1::ColorF(outer.r, outer.g, outer.b, 0.0f)},
            {1.0f, D2D1::ColorF(outer.r, outer.g, outer.b, 0.0f)}};
        ComPtr<ID2D1GradientStopCollection> coll;
        ComPtr<ID2D1RadialGradientBrush> puff;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 4, &coll)) && coll.get())
            dc->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(
                anchor, D2D1::Point2F(), 1.0f, 1.0f), coll.get(), &puff);
        if (puff.get()) {
            for (const TrayPuffView& p : deck.puffs) {
                if (p.t <= 0.0f || p.t >= 1.0f) continue;
                const float e = 1.0f - std::pow(1.0f - p.t, 3.0f);
                const float alpha = p.t < 0.7f ? 0.95f - 0.15f * (p.t / 0.7f)
                                               : 0.8f * (1.0f - (p.t - 0.7f) / 0.3f);
                const float radius = 9.0f * scale_ * (0.2f + (p.size - 0.2f) * e);
                const D2D1_POINT_2F c = D2D1::Point2F(
                    anchor.x + std::cos(p.angle) * p.dist * e * scale_,
                    anchor.y + (std::sin(p.angle) * p.dist - 6.0f) * e * scale_);
                puff->SetCenter(c);
                puff->SetGradientOriginOffset(D2D1::Point2F(-radius * 0.3f, -radius * 0.3f));
                puff->SetRadiusX(radius);
                puff->SetRadiusY(radius);
                puff->SetOpacity(std::clamp(alpha, 0.0f, 1.0f));
                dc->FillEllipse(D2D1::Ellipse(c, radius, radius), puff.get());
            }
        }
    }

    // Footer: pager (‹ n / N ›) + totals left, 清空 right. Skip while only
    // exiting ghosts remain (tray already cleared).
    if (deck.live_count > 0) {
        const std::wstring index_text = TrayIndexText(deck);
        const TrayFooterGeom f = TrayFooterGeometry(panel_rc, scale_,
            deck.comparing ? 1 : deck.total_count,
            MeasureTextWidth(factory, compositor_->SmallFormat(), index_text), deck.can_compare);
        if (f.pager) {
            auto pager_button = [&](const D2D1_RECT_F& rc, const wchar_t* glyph,
                                    const wchar_t* fallback, HitTestResult::Region region) {
                const bool hot = vm.hover_region == static_cast<int>(region);
                if (hot) {
                    D2D1_COLOR_F hf = theme.fill_hover;
                    painter_.FillRoundedRect(rc, 6.0f * scale_, hf);
                }
                DrawIconText(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                             glyph, fallback, hot ? theme.text : theme.text_secondary, 0.62f);
            };
            pager_button(f.prev, L"\xE76B", L"\u2039", HitTestResult::TrayPrev);
            pager_button(f.next, kIconChevronRight, L"\u203A", HitTestResult::TrayNext);
            painter_.DrawText(index_text, f.index, compositor_->SmallFormat(),
                              theme.text_secondary, fluent::HorizontalAlignment::Center);
        }
        wchar_t footer[96]{};
        const std::wstring size_text = pulse::format::ByteSize(deck.total_size, true);
        if (deck.batch_count > 1)
            swprintf_s(footer,
                pulse::l10n::Get(pulse::l10n::StringId::TotalSizeBatchesFormat).c_str(),
                size_text.c_str(), deck.batch_count);
        else
            swprintf_s(footer,
                pulse::l10n::Get(pulse::l10n::StringId::TotalSizeFormat).c_str(),
                size_text.c_str());
        std::wstring totals = f.pager ? std::wstring(L"\xB7 ") + footer : std::wstring(footer);
        if (factory) {
            auto measure = [&](const std::wstring& s) {
                return MeasureTextWidth(factory, compositor_->SmallFormat(), s);
            };
            const float avail = std::max(0.0f, f.totals.right - f.totals.left);
            // Next to the pager the sentence rarely fits: fall back to the bare
            // size ("1.6 MB") before cutting anything with an ellipsis.
            if (f.pager && measure(totals) > avail) totals = size_text;
            // A lone "…" next to the pager says nothing: leave the slot empty.
            if (f.pager && measure(totals) > avail) totals.clear();
            totals = FitEndEllipsis(totals, avail, measure);
        }
        painter_.DrawText(totals, f.totals, compositor_->SmallFormat(), theme.text_secondary);
        if (deck.can_compare) {
            const bool cmp_hot = vm.hover_region == static_cast<int>(HitTestResult::TrayCompare) &&
                                 vm.hover_control_index == 0;
            const float cr = (f.compare.bottom - f.compare.top) * 0.5f;
            if (deck.comparing) {
                D2D1_COLOR_F on = theme.accent;
                on.a *= cmp_hot ? 0.28f : 0.18f;
                painter_.FillRoundedRect(f.compare, cr, on);
            } else if (cmp_hot) {
                painter_.FillRoundedRect(f.compare, cr, theme.fill_hover);
            }
            painter_.DrawText(pulse::l10n::Get(pulse::l10n::StringId::TrayCompare), f.compare,
                              compositor_->SmallFormat(),
                              deck.comparing || cmp_hot ? theme.accent : theme.text_secondary,
                              fluent::HorizontalAlignment::Center);
        }
        const bool clear_hovered =
            vm.hover_region == static_cast<int>(HitTestResult::TrayClear);
        const float clear_w = 72.0f * scale_;
        const D2D1_RECT_F clear_rc = D2D1::RectF(panel_rc.right - 10.0f * scale_ - clear_w,
            f.row.top, panel_rc.right - 10.0f * scale_, f.row.bottom);
        const float clear_r = (clear_rc.bottom - clear_rc.top) * 0.5f;
        if (clear_hovered) {
            D2D1_COLOR_F hot_fill = theme.danger;
            hot_fill.a *= 0.12f;
            painter_.FillRoundedRect(clear_rc, clear_r, hot_fill);
        }
        painter_.DrawText(pulse::l10n::Get(pulse::l10n::StringId::ClearAll), clear_rc,
                          compositor_->SmallFormat(), theme.danger,
                          fluent::HorizontalAlignment::Center);
    }
}
float MainRenderer::SidebarMaxScroll(const WindowViewModel& vm, float window_w,
                                     float window_h) const {
    const D2D1_RECT_F sb = SidebarRect(window_w, window_h);
    const auto bar = SidebarScrollbarSpec(vm, sb, scale_, SidebarOnRight());
    return bar.enabled ? std::max(0.0f, bar.content_extent - bar.viewport_extent) : 0.0f;
}

bool MainRenderer::SidebarScrollbarGeometry(const WindowViewModel& vm, float window_w,
                                            float window_h, D2D1_RECT_F& track,
                                            D2D1_RECT_F& thumb, float& max_scroll) const {
    const auto bar = SidebarScrollbarSpec(vm, SidebarRect(window_w, window_h), scale_, SidebarOnRight());
    track = bar.viewport;
    thumb = fluent::ScrollbarThumbRect(bar, scale_);
    max_scroll = bar.enabled ? std::max(0.0f, bar.content_extent - bar.viewport_extent) : 0.0f;
    return max_scroll > 0.0f && thumb.bottom > thumb.top;
}

bool MainRenderer::SidebarFavoritesScrollbarGeometry(const WindowViewModel& vm, float window_w, float window_h,
                                                     D2D1_RECT_F& track, D2D1_RECT_F& thumb,
                                                     float& max_scroll, D2D1_RECT_F* visible) const {
    std::vector<SidebarSlot> slots;
    SidebarFavoritesLayout favorites;
    LayoutSidebar(vm, SidebarRect(window_w, window_h), scale_, slots, nullptr, &favorites);
    if (visible) *visible = favorites.clip;
    track = favorites.bar.viewport;
    thumb = fluent::ScrollbarThumbRect(favorites.bar, scale_);
    max_scroll = std::max(0.0f, favorites.bar.content_extent - favorites.bar.viewport_extent);
    return favorites.bar.enabled && favorites.clip.bottom > favorites.clip.top && thumb.bottom > thumb.top;
}

} // namespace pulse::ui
