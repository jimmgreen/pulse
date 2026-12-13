// ui_details_panel.cpp — Details panel draw and content height.
#include "ui_renderer.h"
#include "../fs/cloud_state.h"
#include "preview_footer_layout.h"
#include "thumbnail_artwork_layout.h"
#include "ui_renderer_internal.h"
#include "window_glass_theme.h"
#include "../common/localization.h"
#include "tab_shape.h"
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
#include <unordered_map>

namespace pulse::ui {

namespace {
// Details motion (animation phase 7b, pulse_motion_v2): when the selection
// moves to another item, the name, buttons and properties are revealed top
// to bottom - a soft edge sweeps down the panel while the content rises
// 6 dip - so the panel reads as new instead of flickering in place. Held
// arrow keys (changes under 160 ms apart) just swap. The pinned preview well
// above (it may hold a preview-handler window) does not move. State per
// renderer lives here; frames come from the renderer's frame pump
// (RequestMotionFrame), asked for only during the sweep.
constexpr float kDetailsSweepMs = 260.0f, kDetailsSweepBandDip = 56.0f, kDetailsRiseDip = 6.0f;
constexpr uint64_t kDetailsRapidMs = 160;

struct DetailsMotion {
    std::wstring path;
    bool seen = false;
    uint64_t last_change = 0;  // NowMs of the last selection change
    uint64_t sweep_at = 0;     // 0: no sweep running
    bool animations = true;
    uint64_t animations_checked = 0;
};

DetailsMotion& DetailsMotionFor(const void* renderer) {
    static std::unordered_map<const void*, DetailsMotion> motions;
    return motions[renderer];
}
}  // namespace

D2D1_RECT_F MainRenderer::DetailsPanelRect(float w, float h) const {
    if (DetailsAtBottom()) {
        // Full height while it opens (as the right-hand card keeps its width);
        // the list above gives way through ContentRect.
        if (DetailsPanelHeight(w, h) <= 0.0f) return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
        const D2D1_RECT_F column = PaneColumnRect(w, h);
        const float ph = (std::min)(details_height_, DetailsMaxHeightDip(w, h)) * scale_;
        return D2D1::RectF(column.left, column.bottom - ph, column.right, column.bottom);
    }
    if (DetailsPanelWidth(w) <= 0.0f) return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    const float pw = EmbeddedPickerLayout() ? std::max(0.0f, DetailsPanelWidth(w) - gap_) : details_width_ * scale_;
    const float top = title_bar_height_ + toolbar_height_ + gap_;
    const float bottom = h - BottomChromeHeight() - gap_;
    const float right = w - gap_ - SidebarTrailingInset(w);  // left of a right-side sidebar
    return D2D1::RectF(right - pw, top, right, bottom);
}
MainRenderer::DetailsSplit MainRenderer::DetailsSplitOf(const D2D1_RECT_F& card,
                                                            const DetailsPanelView& d) const {
    DetailsSplit c;
    c.info = card;
    if (!DetailsAtBottom() || !d.preview_enabled || !d.has_selection) return c;
    const float s = scale_, pad = 12.0f * s;
    // A landscape well (16:10 of the card's inner height), at most a third of
    // the card so the info side keeps room for two columns, and leaving it at
    // least 280 DIP; too little room and there is no well.
    const float h = card.bottom - card.top - 2.0f * pad;
    const float width = (std::min)({h * 1.6f, (card.right - card.left) * 0.34f,
                                    card.right - card.left - 2.0f * pad - 280.0f * s});
    if (h <= 0.0f || width < 96.0f * s) return c;
    c.well = D2D1::RectF(card.left + pad, card.top + pad, card.left + pad + width, card.bottom - pad);
    c.info.left = c.well.right + 0.5f * pad;  // the divider; the column pads its own text
    return c;
}

void MainRenderer::DrawDetailsPanel(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                    const Theme& theme) {
    details_preview_bounds_ = {};
    const D2D1_RECT_F card = DetailsPanelRect(rect.right, rect.bottom);
    if (card.right - card.left <= 1.0f || !compositor_ || !compositor_->Dc()) return;
    ID2D1DeviceContext* dc = compositor_->Dc();
    const float s = scale_;
    // Docked at the bottom, everything below draws into the metadata column
    // right of the well, laid out as with the well off.
    const bool bottom = DetailsAtBottom();
    DetailsPanelView info_view;
    const DetailsPanelView& d = DetailsInfoView(vm.details, bottom, info_view);
    const DetailsSplit columns = DetailsSplitOf(card, vm.details);
    const D2D1_RECT_F panel = columns.info;
    // Preview off => zero-height well: the panel starts at the name row.
    const float previewH = d.preview_enabled
        ? DetailsPreviewHeight(panel, s, d.preview_expansion, d, InlineCommands()) : 0.0f;
    DetailsHitRects hit;
    LayoutDetailsPanel(panel, s, d, compositor_->DwriteFactory(),
                       compositor_->SmallFormat(), compositor_, previewH, hit, EmbeddedPickerLayout() && d.preview_only);

    DetailsMotion& dm = DetailsMotionFor(this);
    if (motion_now_ - dm.animations_checked > 2000 || !dm.animations_checked) {
        dm.animations_checked = motion_now_ ? motion_now_ : 1;
        dm.animations = motion::SystemAnimationsEnabled();
    }
    if (d.has_selection && (!dm.seen || d.path != dm.path)) {
        const bool rapid = dm.last_change && motion_now_ - dm.last_change < kDetailsRapidMs;
        dm.sweep_at = dm.seen && !rapid && dm.animations && !IsHighContrast() ? motion_now_ : 0;
        dm.seen = true;
        dm.path = d.path;
        dm.last_change = motion_now_;
    } else if (!d.has_selection && dm.seen) {
        dm.path.clear();
        dm.sweep_at = 0;
    }
    // The inspector stays an independent right-hand card, with its own scroll
    // and splitter. File-pane opacity must not fade these controls.
    const bool dark_ui = ThemeIsDark(theme);
    const float cardRadius = theme.radius_control * s;
    // Share the sidebar sheet so both sides retain the same transparency; in
    // Liquid Glass mode the L1 glass panel already provides the rim.
    if (!glass_style_.Draw(GlassPart::Inspector, card) && !painter_.GlassMode()) {
        MakeBrush(dc, theme.stroke_card, brStrokeCard_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(card.left + 0.5f * s, card.top + 0.5f * s,
                        card.right - 0.5f * s, card.bottom - 0.5f * s),
            cardRadius, cardRadius), brStrokeCard_.get(), 1.0f * s);
    }

    // The splitter runs along the edge that faces the list: left, or top.
    fluent::SplitterSpec resizeSplitter;
    resizeSplitter.bounds = bottom
        ? D2D1::RectF(card.left, card.top - 4.0f * s, card.right, card.top + 4.0f * s)
        : D2D1::RectF(card.left - 4.0f * s, card.top, card.left + 4.0f * s, card.bottom);
    resizeSplitter.vertical = !bottom;
    resizeSplitter.state.hovered =
        vm.hover_region == static_cast<int>(HitTestResult::DetailsResize);
    resizeSplitter.state.pressed = vm.details_resize_pressed;
    painter_.DrawSplitter(resizeSplitter);

    auto text = [&](const std::wstring& str, const D2D1_RECT_F& rc,
                    IDWriteTextFormat* fmt, const D2D1_COLOR_F& color,
                    bool right = false) {
        MakeBrush(dc, color, brText_);
        if (!fmt) return;
        const auto old = fmt->GetTextAlignment();
        fmt->SetTextAlignment(right ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                    : DWRITE_TEXT_ALIGNMENT_LEADING);
        if (glass_style_.Active() && !right) {
            DrawGlassTextEndEllipsis(fmt, brText_.get(), str, rc.left, rc.top,
                                     rc.right - rc.left, rc.bottom - rc.top);
        } else {
            DrawTextRect(dc, fmt, brText_.get(), str, rc.left, rc.top,
                         rc.right - rc.left, rc.bottom - rc.top);
        }
        fmt->SetTextAlignment(old);
    };
    const auto isSectionCollapsed = [&](int id) -> bool {
        if (IsDetailsExtensionSectionId(id)) {
            for (const auto& sec : d.extension_sections) {
                if (sec.section_id == id) return sec.collapsed;
            }
            return false;
        }
        return id >= 0 && id < 32 && (((d.collapsed_mask >> id) & 1u) != 0);
    };
    auto section = [&](const wchar_t* label, float y, int id) {
        const bool hovered = IsHovered(vm, HitTestResult::DetailsSection, id);
        if (hovered && !glass_style_.Widget(GlassWidget::MenuItem, {panel.left + 6 * s, y,
                panel.right - 6 * s, y + 28 * s}, {.hovered = true})) {
            MakeBrush(dc, theme.fill_hover, brFillHover_);
            FillRoundedRect(dc, brFillHover_.get(), panel.left + 6.0f * s, y,
                            panel.right - panel.left - 12.0f * s, 28.0f * s, 6.0f * s);
        }
        // Vector chevron: icon fonts on some machines lack the right-chevron glyph.
        const bool collapsed = isSectionCollapsed(id);
        const bool sec_glass = painter_.GlassMode();
        const bool sec_liquid = (glass_style_.Active() && !IsHighContrast());
        const D2D1_COLOR_F chev_ink = sec_glass ? theme.text : theme.text_secondary;
        const D2D1_COLOR_F title_ink = sec_liquid ? theme.text : sec_glass
            ? (dark_ui ? MixColor(theme.accent, HexColor(0xFFFFFF), 0.44f)
                       : MixColor(theme.accent, HexColor(0x04070D), 0.36f))
            : theme.accent;
        MakeBrush(dc, chev_ink, brText_);
        const float cx = panel.left + 17.0f * s;
        const float cy = y + 14.0f * s;
        const float t = (sec_glass ? 1.5f : 1.3f) * s;
        if (collapsed) {
            dc->DrawLine(D2D1::Point2F(cx - 2.0f * s, cy - 4.0f * s),
                         D2D1::Point2F(cx + 2.0f * s, cy), brText_.get(), t);
            dc->DrawLine(D2D1::Point2F(cx + 2.0f * s, cy),
                         D2D1::Point2F(cx - 2.0f * s, cy + 4.0f * s), brText_.get(), t);
        } else {
            dc->DrawLine(D2D1::Point2F(cx - 4.0f * s, cy - 2.0f * s),
                         D2D1::Point2F(cx, cy + 2.0f * s), brText_.get(), t);
            dc->DrawLine(D2D1::Point2F(cx, cy + 2.0f * s),
                         D2D1::Point2F(cx + 4.0f * s, cy - 2.0f * s), brText_.get(), t);
        }
        text(label, D2D1::RectF(panel.left + 28.0f * s, y + 4.0f * s,
                                panel.right - 12.0f * s, y + 24.0f * s),
             compositor_->SmallFormat(), title_ink);
    };
    auto centeredText = [&](const std::wstring& str, const D2D1_RECT_F& rc,
                            IDWriteTextFormat* fmt, const D2D1_COLOR_F& color) {
        if (!fmt) return;
        MakeBrush(dc, color, brText_);
        const auto oldAlignment = fmt->GetTextAlignment();
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        DrawTextRect(dc, fmt, brText_.get(), str, rc.left, rc.top,
                     rc.right - rc.left, rc.bottom - rc.top);
        fmt->SetTextAlignment(oldAlignment);
    };
    auto& controls = glass_style_.Active() ? glass_style_ : painter_.Glass();
    // 液态玻璃：面板里的按钮是柔和的胶囊（浅白底、无描边），和画廊的 clear 按钮一致。
    const bool liquid_btn = (glass_style_.Active() && !IsHighContrast());
    const auto soft_pill = [&](const D2D1_RECT_F& rc, bool hot) {
        const float rr = (std::min)(16.0f * s, 0.5f * (rc.bottom - rc.top));
        const D2D1_COLOR_F f = dark_ui ? D2D1::ColorF(1.0f, 1.0f, 1.0f, hot ? 0.12f : 0.06f)
                                       : D2D1::ColorF(1.0f, 1.0f, 1.0f, hot ? 0.92f : 0.62f);
        painter_.FillRoundedRect(rc, rr, f);
        if (!dark_ui) painter_.StrokeRoundedRect(rc, rr, D2D1::ColorF(0.10f, 0.20f, 0.40f, hot ? 0.10f : 0.06f), 1.0f);
    };
    const auto glass_action = [&](D2D1_RECT_F rc, bool hot, bool primary = false) {
        return controls.Widget(primary ? GlassWidget::Accent : GlassWidget::Button,
            rc, {.hovered = hot}, primary ? theme.accent : D2D1_COLOR_F{});
    };
    auto ghostButton = [&](const D2D1_RECT_F& rc, const wchar_t* glyph,
                           const std::wstring& label, bool hovered) {
        const bool ghost_glass = glass_action(rc, hovered);
        if (!ghost_glass && liquid_btn) {
            soft_pill(rc, hovered);
        } else if (!ghost_glass) {
            if (hovered) {
                MakeBrush(dc, theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), rc.left, rc.top,
                                rc.right - rc.left, rc.bottom - rc.top, 12.0f * s);
            }
            MakeBrush(dc, theme.stroke_card, brStrokeCard_);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, 12.0f * s, 12.0f * s),
                                     brStrokeCard_.get(), 1.0f);
        }
        if (glyph) DrawIconText(rc.left + 6.0f * s, rc.top, 20.0f * s,
                                rc.bottom - rc.top, glyph, L"?", theme.text_secondary, 0.72f);
        text(label, D2D1::RectF(rc.left + 28.0f * s, rc.top, rc.right - 4.0f * s, rc.bottom),
             compositor_->SmallFormat(), theme.text);
    };

    if (EmbeddedPickerLayout() && d.preview_only && d.picker_save_mode) {
        const auto layout = LayoutPickerSavePreview(panel, s, d.picker_save_to_tray);
        details_preview_bounds_ = {};
        dc->PushAxisAlignedClip(panel, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        const auto draw_text = [&](const std::wstring& value, D2D1_RECT_F bounds, IDWriteTextFormat* fmt, const D2D1_COLOR_F& color) {
            if (!fmt || bounds.right <= bounds.left || bounds.bottom <= bounds.top || value.empty()) return;
            MakeBrush(dc, color, brText_);
            DrawTextEndEllipsis(compositor_, fmt, brText_.get(), value,
                bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top);
        };
        const auto draw_kv = [&](const D2D1_RECT_F& row, l10n::StringId key_id, const std::wstring& val, const D2D1_COLOR_F& val_color) {
            if (row.right <= row.left || row.bottom <= row.top) return;
            const std::wstring key = l10n::Get(key_id);
            const float kw = std::min((row.right - row.left) * 0.44f,
                MeasureLayoutText(compositor_, compositor_->DwriteFactory(), compositor_->SmallFormat(), key) + 8.0f * s);
            draw_text(key, {row.left, row.top, row.left + kw, row.bottom}, compositor_->SmallFormat(), theme.text_secondary);
            draw_text(val, {row.left + kw, row.top, row.right, row.bottom}, compositor_->SmallFormat(), val_color);
        };
        const bool hc = IsHighContrast();
        const D2D1_COLOR_F ok_ink = hc ? theme.text : (dark_ui ? HexColor(0x6CCB5F) : HexColor(0x0F7B0F));
        const D2D1_COLOR_F warn_ink = hc ? theme.text : (dark_ui ? HexColor(0xFCE100) : HexColor(0x9D5D00));

        if (d.picker_save_to_tray) {
            draw_text(l10n::Get(l10n::StringId::PickerSaveToTrayHeading), layout.heading, compositor_->HeaderFormat(), theme.text);
            std::wstring loc_val = l10n::Get(l10n::StringId::PickerSaveToTrayLocationVal);
            if (const auto pos = loc_val.find(L"{path}"); pos != std::wstring::npos)
                loc_val.replace(pos, 6, d.save_folder_text.empty() ? L"Pulse\\shelf" : d.save_folder_text);
            draw_kv(layout.kv_rows[0], l10n::StringId::Location, loc_val, theme.text);
            std::wstring count_val = l10n::Get(l10n::StringId::PickerSaveToTrayInTrayValue);
            if (const auto pos = count_val.find(L"{count}"); pos != std::wstring::npos)
                count_val.replace(pos, 7, std::to_wstring(d.save_tray_count));
            draw_kv(layout.kv_rows[1], l10n::StringId::PickerSaveToTrayInTrayLabel, count_val, theme.text);
            draw_kv(layout.kv_rows[2], l10n::StringId::PickerSaveDestDisk, d.save_disk_text, theme.text);
            if (layout.banner.right > layout.banner.left) {
                fluent::InfoNoteSpec note{};
                note.bounds = layout.banner;
                note.kind = fluent::InfoBarKind::Warning;
                note.text = l10n::Get(l10n::StringId::PickerSaveToTrayTempHint);
                painter_.DrawInfoNote(note);
            }
            if (layout.divider.right > layout.divider.left) {
                MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
                dc->FillRectangle(layout.divider, brStrokeDivider_.get());
            }
            draw_text(l10n::Get(l10n::StringId::PickerSaveToTrayLaterTitle), layout.subheading, compositor_->SmallFormat(), theme.text_secondary);
            static constexpr l10n::StringId kBullets[3] = {
                l10n::StringId::PickerSaveToTrayLater1,
                l10n::StringId::PickerSaveToTrayLater2,
                l10n::StringId::PickerSaveToTrayLater3
            };
            float by = layout.subheading.bottom + 6.0f * s;
            const float bw = std::max(1.0f, layout.subheading.right - layout.subheading.left);
            const float b_limit = panel.bottom - 10.0f * s;
            for (size_t i = 0; i < 3; ++i) {
                const std::wstring btext = l10n::Get(kBullets[i]);
                const float bh = std::max(18.0f * s, painter_.MeasureWrappedCaptionHeight(btext, bw));
                if (by + bh > b_limit) break;
                painter_.DrawWrappedCaption(btext, D2D1::Point2F(layout.subheading.left, by), bw, theme.text_secondary);
                by += bh + 6.0f * s;
            }
        } else {
            draw_text(l10n::Get(l10n::StringId::PickerSaveHereHeading), layout.heading, compositor_->HeaderFormat(), theme.text);
            draw_kv(layout.kv_rows[0], l10n::StringId::PickerSaveDestFolder, d.save_folder_text, theme.text);
            draw_kv(layout.kv_rows[1], l10n::StringId::PickerSameNameSeries, d.save_series_text, theme.text);
            draw_kv(layout.kv_rows[2], l10n::StringId::PickerSaveDestDisk, d.save_disk_text, theme.text);
            draw_kv(layout.kv_rows[3], l10n::StringId::PickerSaveDestPerm, d.save_perm_text, d.save_perm_ok ? ok_ink : warn_ink);
            draw_kv(layout.kv_rows[4], l10n::StringId::PickerSaveDestSync, d.save_sync_text, theme.text_secondary);
            if (layout.banner.right > layout.banner.left && !d.save_banner_text.empty()) {
                fluent::InfoNoteSpec note{};
                note.bounds = layout.banner;
                note.kind = d.save_clash ? fluent::InfoBarKind::Warning : fluent::InfoBarKind::Success;
                note.text = d.save_banner_text;
                painter_.DrawInfoNote(note);
            }
            if (layout.divider.right > layout.divider.left) {
                MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
                dc->FillRectangle(layout.divider, brStrokeDivider_.get());
            }
            draw_text(l10n::Get(l10n::StringId::PickerSaveAfterHeading), layout.subheading, compositor_->SmallFormat(), theme.text_secondary);
            const auto draw_after = [&](const D2D1_RECT_F& row, l10n::StringId label, bool checked, HitTestResult::Region region) {
                if (row.right <= row.left || row.bottom <= row.top) return;
                fluent::ControlState st{};
                st.enabled = d.save_after_available;
                st.checked = checked;
                st.hovered = st.enabled && IsHovered(vm, region);
                painter_.DrawCheckBox(row, l10n::Get(label), st, compositor_->SmallFormat());
            };
            draw_after(layout.after_show, l10n::StringId::PickerSaveAfterShowShort, d.save_after_show, HitTestResult::DetailsSaveAfterShow);
            draw_after(layout.after_copy, l10n::StringId::PickerSaveAfterCopyShort, d.save_after_copy, HitTestResult::DetailsSaveAfterCopy);
        }
        dc->PopAxisAlignedClip();
        return;
    }

    if (!d.has_selection) {
        const D2D1_RECT_F content = D2D1::RectF(
            panel.left + 16.0f * s, panel.top + 16.0f * s,
            panel.right - 16.0f * s, panel.bottom - 16.0f * s);
        const float availableWidth = std::max(0.0f, content.right - content.left);
        // A short bottom card shrinks the art so it still fits above its title.
        const float artWidth = std::min({180.0f * s, availableWidth,
            std::max(0.0f, content.bottom - content.top - 26.0f * s) * 320.0f / 240.0f});
        const float artHeight = artWidth * 240.0f / 320.0f;
        const float titleHeight = 24.0f * s;
        const float gap = 2.0f * s;
        const float totalHeight = artHeight + gap + titleHeight;
        const float top = content.top + std::max(
            0.0f, ((content.bottom - content.top) - totalHeight) * 0.5f);
        const D2D1_RECT_F art = D2D1::RectF(
            (content.left + content.right - artWidth) * 0.5f, top,
            (content.left + content.right + artWidth) * 0.5f, top + artHeight);
        const float svgOpacity = 1.0f;
        if (!DrawNoSelectionSvg(art, svgOpacity)) {
            fluent::EmptyStateSpec empty;
            empty.bounds = content;
            empty.glyph = kIconFile;
            empty.title = pulse::l10n::Get(pulse::l10n::StringId::DetailsNoSelection);
            painter_.DrawEmptyState(empty);
            return;
        }
        centeredText(pulse::l10n::Get(pulse::l10n::StringId::DetailsNoSelection),
            D2D1::RectF(content.left, art.bottom + gap,
                        content.right, art.bottom + gap + titleHeight),
            compositor_->HeaderFormat(), theme.text_secondary);
        return;
    }

    if (EmbeddedPickerLayout() && d.preview_only) {
        const auto layout = LayoutPickerPreview(panel, s, previewH, d.picker_archive);
        details_preview_bounds_ = layout.preview;
        dc->PushAxisAlignedClip(panel, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        const auto line = [&](const std::wstring& value, D2D1_RECT_F bounds, const D2D1_COLOR_F& color) {
            if (bounds.right <= bounds.left || bounds.bottom <= bounds.top || value.empty()) return;
            MakeBrush(dc, color, brText_);
            DrawTextEndEllipsis(compositor_, compositor_->SmallFormat(), brText_.get(), value,
                bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top);
        };
        line(d.name, layout.name, theme.text);
        auto subtitle = d.subtitle_text.empty() ? FormatListType(d.name, d.is_dir) : d.subtitle_text;
        if (!d.is_dir) subtitle += L" \u00B7 " + format::ByteSize(d.size_value);
        line(subtitle, layout.subtitle, theme.text_secondary);
        if (d.modified_value) {
            const FILETIME time{static_cast<DWORD>(d.modified_value), static_cast<DWORD>(d.modified_value >> 32)};
            line(l10n::Get(l10n::StringId::Modified) + L" " + format::LocalFileTime(time), layout.modified, theme.text_secondary);
        }
        line(path::FriendlyPathText(d.path), layout.location, theme.text_secondary);
        const auto action = [&](D2D1_RECT_F bounds, l10n::StringId label, HitTestResult::Region region) {
            if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return;
            fluent::ControlState state;
            state.hovered = IsHovered(vm, region);
            painter_.DrawButton({bounds, {}, {}, fluent::ButtonKind::Standard, state});
            bounds.left += 8.0f * s; bounds.right -= 8.0f * s;
            line(l10n::Get(label), bounds, theme.text);
        };
        if (d.picker_archive)
            action(layout.enter_archive, l10n::StringId::PickerEnterArchive, HitTestResult::DetailsOpen);
        action(layout.copy_path, l10n::StringId::CopyPath, HitTestResult::DetailsCopyPath);
        action(layout.reveal, l10n::StringId::AiAsstShowInPulse, HitTestResult::DetailsNewTab);
        if (layout.footer_hint.right > layout.footer_hint.left) {
            float hx = layout.footer_hint.left;
            const float hy = layout.footer_hint.top;
            const float hh = layout.footer_hint.bottom - hy;
            const auto draw_kbd_hint = [&](const std::wstring& key, const std::wstring& desc) {
                const float kw = std::max(22.0f * s, painter_.MeasureBadgeWidth(key));
                if (hx + kw > layout.footer_hint.right) return;
                painter_.DrawBadge({{hx, hy + 1.0f * s, hx + kw, hy + hh - 1.0f * s}, key, fluent::BadgeKind::Keycap});
                hx += kw + 4.0f * s;
                const float dw = MeasureLayoutText(compositor_, compositor_->DwriteFactory(), compositor_->SmallFormat(), desc);
                if (hx < layout.footer_hint.right) {
                    line(desc, {hx, hy, std::min(layout.footer_hint.right, hx + dw + 2.0f * s), layout.footer_hint.bottom}, theme.text_secondary);
                    hx += dw + 10.0f * s;
                }
            };
            draw_kbd_hint(l10n::Get(l10n::StringId::PickerPreviewSpaceKey), l10n::Get(l10n::StringId::PickerPreviewSpaceHint));
            draw_kbd_hint(L"Ctrl C", l10n::Get(l10n::StringId::CopyPath));
        }
        dc->PopAxisAlignedClip();
        return;
    }

    const float pad = 12.0f * s;
    // Bottom dock: the well on the left is the same embedded host as the
    // right-hand panel's (details_preview_bounds_), a divider before the column.
    if (columns.well.right > columns.well.left) {
        const D2D1_RECT_F well = columns.well;
        // A quiet backdrop: the well reads as a frame while the preview loads
        // or when the type has none.
        if (!controls.Widget(GlassWidget::Card, well, {}))
            painter_.FillRoundedRect(well, 8.0f * s, WithAlpha(theme.text, dark_ui ? 0.06f : 0.04f));
        if (vm.details.multi_count <= 1) {
            // The type's glyph, under the preview host: what shows while it
            // loads or when the type has no preview.
            const float gx = (well.left + well.right) * 0.5f, gy = (well.top + well.bottom) * 0.5f;
            DrawIconText(gx - 24.0f * s, gy - 24.0f * s, 48.0f * s, 48.0f * s,
                         vm.details.is_dir ? L"\xE8B7" : kIconFile, L"",
                         WithAlpha(theme.text_secondary, 0.5f), 1.0f);
            details_preview_bounds_ = D2D1::RectF(well.left + 2.0f * s, well.top + 2.0f * s,
                                                  well.right - 2.0f * s, well.bottom - 2.0f * s);
            if (!vm.details.is_dir) {
                std::vector<PreviewProperty> ignored;
                details_cache_.Properties(vm.details.path, vm.details.attrs, vm.details.view_generation,
                    vm.details.modified_value, vm.details.size_value, ignored);
            }
        } else {
            wchar_t count[64]{};
            swprintf_s(count, l10n::Get(l10n::StringId::ItemsCountFormat).c_str(), vm.details.multi_count);
            centeredText(count, well, compositor_->SmallFormat(), theme.text_secondary);
        }
    }
    dc->PushAxisAlignedClip(panel, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const float previewTop = panel.top + pad;
    float y = previewTop;

    // Content and playback are rendered by the same embedded host as Space.
    // This renderer owns only the panel layout and metadata beneath it.
    if (d.preview_enabled && previewH > 0.0f) {
        const auto preview = D2D1::RectF(panel.left + pad, previewTop,
            panel.right - pad, previewTop + previewH);
        const bool glass_well = controls.Widget(GlassWidget::Card, preview, {});
        if (d.multi_count <= 1) {
            // The child preview host takes over once ready. Reuse only an
            // already uploaded still for the same file while it starts.
            if (glass_well) {
                const auto inner = D2D1::RectF(preview.left + 8 * s, preview.top + 8 * s,
                                               preview.right - 8 * s, preview.bottom - 8 * s);
                if (inner.right > inner.left && inner.bottom > inner.top) {
                    const bool cached = !d.is_dir && IsPictureCanvasPath(d.path) &&
                        thumbnail_cache_.DrawCachedGridThumbnail(dc, inner, d.path, d.attrs, 256,
                            d.modified_value, d.size_value, 1.0f, false, nullptr) == PreviewDrawResult::Bitmap;
                    if (!cached && inner.bottom - inner.top >= 48 * s) {
                        const float cx = (preview.left + preview.right) * 0.5f;
                        const float cy = (preview.top + preview.bottom) * 0.5f;
                        DrawIconText(cx - 24 * s, cy - 24 * s, 48 * s, 48 * s,
                                     d.is_dir ? L"\xE8B7" : kIconFile, L"",
                                     WithAlpha(theme.text_secondary, 0.5f), 1.0f);
                    }
                }
            }
            details_preview_bounds_ = D2D1::RectF(preview.left + 2.0f * s,
                preview.top + 2.0f * s, preview.right - 2.0f * s, preview.bottom - 2.0f * s);
            if (!d.is_dir) {
                std::vector<PreviewProperty> ignored;
                details_cache_.Properties(d.path, d.attrs, d.view_generation,
                    d.modified_value, d.size_value, ignored);
            }
        } else {
            wchar_t count[64]{};
            swprintf_s(count, l10n::Get(l10n::StringId::ItemsCountFormat).c_str(), d.multi_count);
            centeredText(count, preview, compositor_->SmallFormat(), theme.text_secondary);
        }
    }
    const auto toggle = hit.preview_toggle;
    const bool toggle_hot = IsHovered(vm, HitTestResult::DetailsPreviewToggle);
    if (toggle_hot && !controls.Widget(GlassWidget::Quiet, toggle, {.hovered = true})) {
        MakeBrush(dc, theme.fill_hover, brFillHover_);
        FillRoundedRect(dc, brFillHover_.get(), toggle.left, toggle.top,
            toggle.right - toggle.left, toggle.bottom - toggle.top, 4.0f * s);
    }
    MakeBrush(dc, theme.stroke_card, brStrokeCard_);
    dc->DrawLine(D2D1::Point2F(toggle.left, toggle.top),
                 D2D1::Point2F(toggle.right, toggle.top), brStrokeCard_.get(), 1.0f);
    MakeBrush(dc, theme.text_secondary, brText_);
    const auto footer = MakePreviewFooterLayout(toggle, s);
    const float cx = footer.chevron.x;
    const float cy = footer.chevron.y;
    const float direction = d.preview_only ? -1.0f : 1.0f;
    dc->DrawLine(D2D1::Point2F(cx - 4 * s, cy - direction * 2 * s),
        D2D1::Point2F(cx, cy + direction * 2 * s), brText_.get(), 1.4f * s);
    dc->DrawLine(D2D1::Point2F(cx, cy + direction * 2 * s),
        D2D1::Point2F(cx + 4 * s, cy - direction * 2 * s), brText_.get(), 1.4f * s);
    if (d.preview_only) {
        const std::wstring caption_alias = d.path.empty() ? std::wstring()
                                                          : app::AliasStore::Instance().Shown(d.path);
        DrawTextEndEllipsis(compositor_, compositor_->SmallFormat(),
            brText_.get(), caption_alias.empty() ? d.name : caption_alias, footer.caption.left, footer.caption.top,
            footer.caption.right - footer.caption.left, footer.caption.bottom - footer.caption.top);
    }
    if (d.preview_only) { dc->PopAxisAlignedClip(); return; }
    y = previewTop + DetailsPreviewBand(previewH, s) - d.scroll_y * s;
    const D2D1_RECT_F restClip = D2D1::RectF(
        panel.left, hit.preview_toggle.bottom,
        panel.right, panel.bottom);
    dc->PushAxisAlignedClip(restClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // More below the card's edge: the last 20 DIP fade out, so a cut row reads
    // as scrolled rather than clipped flush against the border.
    ComPtr<ID2D1LinearGradientBrush> edge_fade;
    if (panel.top + (hit.content_height_dip - d.scroll_y) * s > panel.bottom + 1.0f * s) {
        // In Liquid Glass mode keep the bottom scroll fade tighter and gentler so
        // collapsible section headers near the bottom (e.g. 基本信息) stay >= 4.5:1.
        const float fade_h = painter_.GlassMode() ? 10.0f * s : 20.0f * s;
        const float fade_end_a = painter_.GlassMode() ? 0.42f : 0.0f;
        const D2D1_GRADIENT_STOP fade_stops[2] = {{0.0f, D2D1::ColorF(0, 0, 0, 1.0f)},
                                                  {1.0f, D2D1::ColorF(0, 0, 0, fade_end_a)}};
        ComPtr<ID2D1GradientStopCollection> fade_set;
        if (FAILED(dc->CreateGradientStopCollection(fade_stops, 2, &fade_set)) || !fade_set.get() ||
            FAILED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, panel.bottom - fade_h),
                                                    D2D1::Point2F(0.0f, panel.bottom)),
                fade_set.get(), &edge_fade)))
            edge_fade.reset();
        if (edge_fade.get())
            dc->PushLayer(D2D1::LayerParameters1(restClip, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                 D2D1::IdentityMatrix(), 1.0f, edge_fade.get()),
                          nullptr);
    }
    // The reveal: an opacity mask whose soft edge sweeps down, and a rise.
    bool sweeping = false;
    D2D1_MATRIX_3X2_F sweep_saved{};
    if (dm.sweep_at) {
        const float t = static_cast<float>(motion_now_ - dm.sweep_at) / kDetailsSweepMs;
        if (t >= 1.0f) {
            dm.sweep_at = 0;
        } else {
            const float p = std::clamp(t, 0.0f, 1.0f);
            const float e = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);
            const float band = kDetailsSweepBandDip * s;
            const float edge = restClip.top - band + e * (restClip.bottom - restClip.top + 2.0f * band);
            const D2D1_GRADIENT_STOP stops[2] = {{0.0f, D2D1::ColorF(0, 0, 0, 1.0f)},
                                                 {1.0f, D2D1::ColorF(0, 0, 0, 0.0f)}};
            ComPtr<ID2D1GradientStopCollection> collection;
            ComPtr<ID2D1LinearGradientBrush> mask;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &collection)) &&
                SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, edge - band), D2D1::Point2F(0.0f, edge)),
                    collection.get(), &mask))) {
                dc->PushLayer(D2D1::LayerParameters1(restClip, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                     D2D1::IdentityMatrix(), 1.0f, mask.get()),
                              nullptr);
                dc->GetTransform(&sweep_saved);
                dc->SetTransform(sweep_saved * D2D1::Matrix3x2F::Translation(0.0f, kDetailsRiseDip * s * (1.0f - e)));
                sweeping = true;
            }
            RequestMotionFrame();
        }
    }

    // Name + star + rename pencil + subtitle (bottom strip: the header band,
    // which does not scroll).
    if (d.strip_layout) y = panel.top + pad + 1.0f * s;
    {
        if (d.multi_count <= 1) {
            const bool starHot = IsHovered(vm, HitTestResult::DetailsStar);
            const bool renHot = IsHovered(vm, HitTestResult::DetailsRename);
            if ((starHot || d.starred) &&
                !controls.Widget(GlassWidget::Quiet, hit.star, {.hovered = starHot, .selected = d.starred})) {
                MakeBrush(dc, d.starred ? WithAlpha(theme.accent, starHot ? 0.28f : 0.18f)
                                        : theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), hit.star.left, hit.star.top,
                                22.0f * s, 22.0f * s, 5.0f * s);
            }
            if (renHot && !controls.Widget(GlassWidget::Quiet, hit.rename, {.hovered = true})) {
                MakeBrush(dc, theme.fill_hover, brFillHover_);
                FillRoundedRect(dc, brFillHover_.get(), hit.rename.left, hit.rename.top,
                                22.0f * s, 22.0f * s, 5.0f * s);
            }
            // Preview on/off: accent-tinted while on, plain while off. Lives on
            // the name row so it is reachable with the well collapsed.
            if (hit.preview_enable.right > hit.preview_enable.left) {
                const bool prevHot = IsHovered(vm, HitTestResult::DetailsPreviewEnable);
                const D2D1_COLOR_F eye_ink = (painter_.GlassMode() && vm.details.preview_enabled)
                    ? (dark_ui ? MixColor(theme.accent, HexColor(0xFFFFFF), 0.36f)
                               : MixColor(theme.accent, HexColor(0x04070D), 0.30f))
                    : (vm.details.preview_enabled ? theme.accent : theme.text_secondary);
                if ((prevHot || vm.details.preview_enabled) && !controls.Widget(GlassWidget::Quiet,
                        hit.preview_enable, {.hovered = prevHot, .selected = vm.details.preview_enabled})) {
                    MakeBrush(dc, vm.details.preview_enabled
                        ? WithAlpha(theme.accent, prevHot ? 0.32f : 0.22f) : theme.fill_hover,
                        brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), hit.preview_enable.left,
                                    hit.preview_enable.top, 22.0f * s, 22.0f * s, 5.0f * s);
                }
                DrawIconText(hit.preview_enable.left, hit.preview_enable.top, 22.0f * s,
                             22.0f * s, L"\xE890", L"eye", eye_ink, 0.72f);
            }
            DrawIconText(hit.star.left, hit.star.top, 22.0f * s, 22.0f * s,
                         d.starred ? L"\xE735" : L"\xE734", L"*",
                         d.starred ? theme.accent : theme.text_secondary, 1.0f);
            DrawIconText(hit.rename.left, hit.rename.top, 22.0f * s, 22.0f * s,
                         L"\xE8AC", L"ren", theme.text_secondary, 0.72f);
        }
        // 别名: the panel names the item the way the list does.
        const std::wstring alias = d.multi_count <= 1 && !d.path.empty()
            ? app::AliasStore::Instance().Shown(d.path) : std::wstring();
        std::wstring shown = alias.empty() ? d.name : alias;
        if (d.multi_count > 1) {
            wchar_t selected[64]{};
            swprintf_s(selected,
                pulse::l10n::Get(pulse::l10n::StringId::SelectedCountFormat).c_str(),
                d.multi_count);
            shown = selected;
        }
        const float nameRight = d.multi_count <= 1
            ? (d.strip_layout ? hit.open.left - 16.0f * s : hit.preview_enable.left - 4.0f * s)
            : panel.right - pad;
        text(shown, D2D1::RectF(panel.left + pad, y, nameRight,
                                y + 22.0f * s),
             compositor_->HeaderFormat(), theme.text);
        std::wstring subtitle = d.subtitle_text;
        if (subtitle.empty())
            subtitle = d.type_text.empty() ? FormatListType(d.name, d.is_dir) : d.type_text;
        // 别名 + 原名: the real name leads the line under the alias.
        if (!alias.empty() && app::AliasStore::Instance().Display() == app::AliasDisplay::Both)
            subtitle = subtitle.empty() ? d.name : d.name + L" \u00B7 " + subtitle;
        if (!subtitle.empty())
            text(subtitle, D2D1::RectF(panel.left + pad, y + 22.0f * s,
                                       d.strip_layout ? nameRight : panel.right - pad, y + 38.0f * s),
                 compositor_->SmallFormat(), theme.text_secondary);
    }
    y += 22.0f * s + 16.0f * s + 8.0f * s;

    // Button row: 打开 / 在新标签打开 / 复制路径 / 更多 (icon over label).
    if (d.multi_count <= 1) {
        auto rowButton = [&](const D2D1_RECT_F& rc, const wchar_t* glyph,
                             const wchar_t* fallback, const wchar_t* label, bool hovered,
                             bool primary, int64_t copied_ms = -1) {
            D2D1_COLOR_F primary_fg = theme.accent_text;
            if (glass_action(rc, hovered, primary)) {
                if (primary) primary_fg = AutoAccentText(theme.accent);
            } else if (primary && liquid_btn) {
                const float rr = (std::min)(16.0f * s, 0.5f * (rc.bottom - rc.top));
                painter_.FillRoundedRect(rc, rr, hovered ? theme.accent_hover : theme.accent);
                primary_fg = AutoAccentText(theme.accent);
            } else if (!primary && liquid_btn) {
                soft_pill(rc, hovered);
            } else if (primary) {
                const bool glass_btn = painter_.GlassMode();
                const D2D1_COLOR_F fill = glass_btn
                    ? GlassPrimaryCtaFill(theme.accent, hovered, false, true, dark_ui)
                    : (hovered ? theme.accent_hover : theme.accent);
                primary_fg = glass_btn ? AutoAccentText(fill) : theme.accent_text;
                MakeBrush(dc, fill, brAccent_);
                FillRoundedRect(dc, brAccent_.get(), rc.left, rc.top, rc.right - rc.left,
                                rc.bottom - rc.top, 12.0f * s);
                if (glass_btn) {
                    MakeBrush(dc, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), brStrokeCard_);
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, 12.0f * s, 12.0f * s),
                                             brStrokeCard_.get(), 1.0f);
                    MakeBrush(dc, theme.stroke_card, brStrokeCard_);
                }
            } else {
                if (hovered) {
                    MakeBrush(dc, theme.fill_hover, brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), rc.left, rc.top,
                                    rc.right - rc.left, rc.bottom - rc.top, 12.0f * s);
                }
                MakeBrush(dc, theme.stroke_card, brStrokeCard_);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, 12.0f * s, 12.0f * s),
                                         brStrokeCard_.get(), 1.0f);
                if (painter_.GlassMode()) {
                    DrawGlassCapsuleSpecularRim(dc, rc, 12.0f * s, s, dark_ui, hovered);
                }
            }
            const D2D1_COLOR_F fg = primary ? primary_fg : theme.text;
            const bool strip = d.strip_layout;
            const bool iconOnly = strip && rc.right - rc.left <= rc.bottom - rc.top + 0.5f * s;
            const float iconL = strip && !iconOnly ? rc.left + 10.0f * s : rc.left;
            const float iconW = strip && !iconOnly ? 20.0f * s : rc.right - rc.left;
            const float iconT = strip ? (rc.top + rc.bottom) * 0.5f - 8.0f * s : rc.top + 3.0f * s;
            if (copied_ms >= 0) {
                // Copy confirmation: the icon pops into a check mark in place.
                const float pop = motion::SystemAnimationsEnabled()
                    ? motion::EaseOutBack(static_cast<float>(copied_ms) /
                                          static_cast<float>(motion::CopyFeedback::kPopMs))
                    : 1.0f;
                const float cx = iconL + iconW * 0.5f;
                const float cy = iconT + 8.0f * s;
                const float half = 9.0f * s;
                D2D1_MATRIX_3X2_F saved{};
                dc->GetTransform(&saved);
                dc->SetTransform(D2D1::Matrix3x2F::Scale(std::max(0.05f, pop), std::max(0.05f, pop),
                                                         D2D1::Point2F(cx, cy)) * saved);
                (void)half;
                DrawIconText(iconL, iconT, iconW, 16.0f * s,
                             L"\xE73E", L"\x2713", theme.accent, 1.0f);
                dc->SetTransform(saved);
            } else {
                DrawIconText(iconL, iconT, iconW, 16.0f * s,
                             glyph, fallback, primary ? primary_fg
                                                      : theme.text_secondary, 1.0f);
            }
            IDWriteTextFormat* fmt = compositor_->SmallFormat();
            if (!fmt) return;
            // Draw through a private text layout so the shared format is never
            // mutated; narrow cells ellipsize (hover tooltip keeps full text).
            if (iconOnly) return;
            const float textW = strip ? rc.right - rc.left - 42.0f * s : rc.right - rc.left - 4.0f * s;
            const float textH = strip ? rc.bottom - rc.top : rc.bottom - rc.top - 22.0f * s;
            ComPtr<IDWriteTextLayout> tl;
            if (compositor_->DwriteFactory() &&
                SUCCEEDED(compositor_->DwriteFactory()->CreateTextLayout(
                    label, static_cast<UINT32>(wcslen(label)), fmt,
                    textW, textH, &tl)) && tl.get()) {
                tl->SetTextAlignment(strip ? DWRITE_TEXT_ALIGNMENT_LEADING : DWRITE_TEXT_ALIGNMENT_CENTER);
                if (strip) tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                const DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                tl->SetTrimming(&trim, nullptr);
                MakeBrush(dc, fg, brText_);
                compositor_->DrawTextLayout(strip ? D2D1::Point2F(rc.left + 32.0f * s, rc.top)
                                                  : D2D1::Point2F(rc.left + 2.0f * s, rc.top + 21.0f * s),
                                   tl.get(), brText_.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        };
        rowButton(hit.open, L"\xE8B7", L"O", pulse::l10n::Get(kDetailsButtonLabels[0]).c_str(),
                  IsHovered(vm, HitTestResult::DetailsOpen), true);
        rowButton(hit.new_tab, L"\xE8A7", L"\x2197", pulse::l10n::Get(kDetailsButtonLabels[1]).c_str(),
                  IsHovered(vm, HitTestResult::DetailsNewTab), false);
        const int64_t copied_ms = copy_feedback_.Elapsed(
            static_cast<int>(HitTestResult::DetailsCopyPath), 0, GetTickCount64());
        rowButton(hit.copy_path, L"\xE8C8", L"C",
                  copied_ms >= 0 ? pulse::l10n::Get(pulse::l10n::StringId::CopiedShort).c_str()
                                 : pulse::l10n::Get(kDetailsButtonLabels[2]).c_str(),
                  IsHovered(vm, HitTestResult::DetailsCopyPath), false, copied_ms);
        rowButton(hit.more, L"\xE712", L"...", pulse::l10n::Get(kDetailsButtonLabels[3]).c_str(),
                  IsHovered(vm, HitTestResult::DetailsMore), false);
        y += 40.0f * s + 4.0f * s;
    }
    // Bottom strip: a hairline under the fixed header; the columns scroll
    // beneath it.
    bool stripClip = false;
    if (d.strip_layout) {
        MakeBrush(dc, theme.stroke_card, brStrokeCard_);
        FillRect(dc, brStrokeCard_.get(), panel.left + pad, hit.strip_divider_y,
                 panel.right - panel.left - 2.0f * pad, 1.0f);
        dc->PushAxisAlignedClip(D2D1::RectF(panel.left, hit.strip_divider_y + 1.0f, panel.right, panel.bottom),
                                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        stripClip = true;
        y = hit.strip_divider_y + 12.0f * s - d.scroll_y * s;
    }

    // Rows draw into the current column: the whole panel, or one strip column.
    float secL = panel.left + pad, secR = panel.right - pad, secKeyW = 96.0f * s;
    auto infoRow = [&](const wchar_t* label, const std::wstring& value, float& iy) {
        text(label, D2D1::RectF(secL, iy, secL + secKeyW, iy + 18.0f * s),
             compositor_->SmallFormat(), theme.text_secondary);
        text(value, D2D1::RectF(secL + secKeyW + 4.0f * s, iy, secR, iy + 18.0f * s),
             compositor_->SmallFormat(), theme.text);
        iy += 18.0f * s;
    };

    if (d.multi_count > 1) {
        text(pulse::l10n::Get(pulse::l10n::StringId::Information),
             D2D1::RectF(panel.left + 12.0f * s, y, panel.right - 12.0f * s,
                                          y + 20.0f * s),
             compositor_->SmallFormat(), theme.accent);
        float iy = y + 20.0f * s;
        infoRow(pulse::l10n::Get(pulse::l10n::StringId::Location).c_str(), d.location_text, iy);
        infoRow(pulse::l10n::Get(pulse::l10n::StringId::KnownSize).c_str(), d.size_text, iy);
        y = iy + 8.0f * s;
    }

    // One section's rows from y, between secL and secR; advances y.
    const auto drawSection = [&](int section_id) {
        switch (section_id) {
        case 0: { // 基本信息
            float iy = y;
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::Location).c_str(), d.location_text, iy);
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::ColumnType).c_str(), !d.type_text.empty()
                        ? d.type_text : FormatListType(d.name, d.is_dir), iy);
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::ColumnSize).c_str(),
                    d.size_pending ? pulse::l10n::Get(pulse::l10n::StringId::Calculating)
                                            : d.size_text, iy);
            if (d.is_dir) infoRow(pulse::l10n::Get(pulse::l10n::StringId::Contains).c_str(), d.contains_text, iy);
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::Created).c_str(), d.created_text, iy);
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::ModifiedTime).c_str(), d.modified_text, iy);
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::LastAccessed).c_str(), d.accessed_text, iy);
            for (const auto& property : d.preview_properties)
                infoRow(pulse::l10n::ServiceText(property.label).c_str(), property.value, iy);
            y = iy + 8.0f * s;
            break;
        }
        case 1: { // 属性: writable checkboxes + 高级… on one row
            fluent::ControlState roState;
            roState.checked = (d.attrs & FILE_ATTRIBUTE_READONLY) != 0;
            roState.hovered = IsHovered(vm, HitTestResult::DetailsAttrToggle, 0);
            painter_.DrawCheckBox(hit.attr_readonly,
                pulse::l10n::Get(pulse::l10n::StringId::ReadOnly), roState);
            fluent::ControlState hidState;
            hidState.checked = (d.attrs & FILE_ATTRIBUTE_HIDDEN) != 0;
            hidState.hovered = IsHovered(vm, HitTestResult::DetailsAttrToggle, 1);
            painter_.DrawCheckBox(hit.attr_hidden,
                pulse::l10n::Get(pulse::l10n::StringId::Hidden), hidState);
            {
                const bool hot = IsHovered(vm, HitTestResult::DetailsAttrToggle, 2);
                const auto& rc = hit.attr_advanced;
                if (!glass_action(rc, hot)) {
                    if (hot) {
                        MakeBrush(dc, theme.fill_hover, brFillHover_);
                        FillRoundedRect(dc, brFillHover_.get(), rc.left, rc.top,
                                        rc.right - rc.left, rc.bottom - rc.top, 12.0f * s);
                    }
                    MakeBrush(dc, theme.stroke_card, brStrokeCard_);
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, 12.0f * s, 12.0f * s),
                                             brStrokeCard_.get(), 1.0f);
                    if (painter_.GlassMode()) {
                        DrawGlassCapsuleSpecularRim(dc, rc, 12.0f * s, s, dark_ui, hot);
                    }
                }
                IDWriteTextFormat* fmt = compositor_->SmallFormat();
                if (fmt) {
                    const auto old = fmt->GetTextAlignment();
                    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    MakeBrush(dc, theme.text, brText_);
                    DrawTextRect(dc, fmt, brText_.get(),
                                 pulse::l10n::Get(pulse::l10n::StringId::Advanced),
                                 rc.left, rc.top, rc.right - rc.left,
                                 rc.bottom - rc.top);
                    fmt->SetTextAlignment(old);
                }
            }
            y += 24.0f * s + 8.0f * s;
            break;
        }
        case 2: { // 标签: 添加标签 row + preset chips (toggle on click)
            ghostButton(hit.tag_add, kIconAdd,
                        pulse::l10n::Get(pulse::l10n::StringId::AddTag),
                        IsHovered(vm, HitTestResult::DetailsTagAdd));
            for (size_t i = 0; i < hit.preset_chips.size(); ++i) {
                const auto& rc = hit.preset_chips[i];
                const auto& chip = d.preset_tags[i];
                const bool hot = IsHovered(vm, HitTestResult::DetailsPresetTag,
                                           chip.tag_index);
                D2D1_COLOR_F fill = chip.color;
                fill.a *= chip.assigned ? (hot ? 0.34f : 0.24f)
                                        : (hot ? 0.10f : 0.05f);
                if (controls.Widget(GlassWidget::Card, rc, {.hovered = hot})) {
                    painter_.FillRoundedRect(rc, 10.0f * s, fill);
                    const float center = (rc.top + rc.bottom) * 0.5f;
                    controls.Widget(GlassWidget::Tag, {rc.left + 5 * s, center - 6 * s,
                        rc.left + 17 * s, center + 6 * s}, {.hovered = hot}, chip.color);
                } else {
                    MakeBrush(dc, fill, brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), rc.left, rc.top,
                                    rc.right - rc.left, rc.bottom - rc.top, 11.0f * s);
                    D2D1_COLOR_F border = chip.color;
                    border.a *= chip.assigned ? 0.55f : 0.22f;
                    MakeBrush(dc, border, brStrokeCard_);
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, 11.0f * s, 11.0f * s),
                                             brStrokeCard_.get(), 1.0f);
                    MakeBrush(dc, chip.color, brTagDot_);
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rc.left + 11.0f * s,
                        (rc.top + rc.bottom) * 0.5f), 3.5f * s, 3.5f * s), brTagDot_.get());
                }
                const D2D1_COLOR_F saved_bg = text_background_;
                text_background_ = BlendOver(fill, theme.bg);
                // The chip caps its text at 72 DIP: a longer name ends in "…", not cut.
                MakeBrush(dc, chip.assigned ? theme.text : theme.text_secondary, brText_);
                DrawGlassTextEndEllipsis(compositor_->SmallFormat(), brText_.get(), chip.name,
                                         rc.left + 19.0f * s, rc.top,
                                         (std::max)(0.0f, rc.right - 4.0f * s - (rc.left + 19.0f * s)),
                                         rc.bottom - rc.top);
                text_background_ = saved_bg;
            }
            y = hit.preset_chips.empty() ? (y + 26.0f * s + 6.0f * s + 8.0f * s)
                : (hit.preset_chips.back().bottom + 8.0f * s);
            break;
        }
        case 3: { // 安全
            float iy = y;
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::Owner).c_str(),
                    d.owner_text.empty() ? pulse::l10n::Get(pulse::l10n::StringId::LoadingEllipsis)
                                         : d.owner_text, iy);
            {
                const bool hot = IsHovered(vm, HitTestResult::DetailsSecurityChange);
                text(pulse::l10n::Get(pulse::l10n::StringId::Change),
                     D2D1::RectF(hit.security_change.left, y,
                                 hit.security_change.right, y + 18.0f * s),
                     compositor_->SmallFormat(),
                     hot ? theme.accent_hover : theme.accent, true);
            }
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::Permissions).c_str(),
                    d.permissions_text.empty() ? pulse::l10n::Get(pulse::l10n::StringId::LoadingEllipsis)
                                               : d.permissions_text, iy);
            y = iy + 8.0f * s;
            break;
        }
        case 4: { // 其他
            float iy = y;
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::Drive).c_str(),
                    d.drive_text.empty() ? pulse::l10n::Get(pulse::l10n::StringId::LoadingEllipsis)
                                         : d.drive_text, iy);
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::FileSystem).c_str(),
                    d.fs_text.empty() ? pulse::l10n::Get(pulse::l10n::StringId::LoadingEllipsis)
                                      : d.fs_text, iy);
            infoRow(pulse::l10n::Get(pulse::l10n::StringId::FreeSpace).c_str(),
                    d.free_space_text.empty() ? pulse::l10n::Get(pulse::l10n::StringId::LoadingEllipsis)
                                              : d.free_space_text, iy);
            y = iy + 8.0f * s;
            break;
        }
        case 5: { // Git
            using Sid = pulse::l10n::StringId;
            const bool plain = d.git_plain_terms;
            float iy = y;
            infoRow(pulse::l10n::Get(Sid::GitScBranch).c_str(), d.git_branch_text, iy);
            const float state_y = iy;
            infoRow(pulse::l10n::Get(Sid::ColumnStatus).c_str(), std::wstring(), iy);
            std::wstring state_str = d.git_state_text;
            if (!d.is_dir && d.git_summary_ready && (d.git_added > 0 || d.git_deleted > 0)) {
                state_str += L"  (+" + std::to_wstring(d.git_added) + L" \u2212" + std::to_wstring(d.git_deleted) + L")";
            }
            text(state_str, D2D1::RectF(secL + secKeyW + 4.0f * s, state_y,
                                        secR, state_y + 18.0f * s),
                 compositor_->SmallFormat(),
                 d.git_mark != GitMark::None ? GitMarkColor(d.git_mark, dark_ui) : theme.text);

            const std::wstring open_lbl = (!d.is_dir && d.git_mark != GitMark::None)
                ? pulse::l10n::Get(plain ? Sid::GitViewChangesPlain : Sid::GitViewChangesGit)
                : pulse::l10n::Get(Sid::GitScMenu);
            ghostButton(hit.git_open, L"\xF003", open_lbl, IsHovered(vm, HitTestResult::DetailsGitOpen));
            y = hit.git_open.bottom + 6.0f * s;

            if (hit.git_stage.right > hit.git_stage.left) {
                const bool currently_staged = d.git_staged && !d.git_unstaged;
                const Sid stg_id = currently_staged
                    ? (plain ? Sid::GitStagedOnePlain : Sid::GitScUnstage)
                    : (plain ? Sid::GitStageOnePlain : Sid::GitScStage);
                ghostButton(hit.git_stage, currently_staged ? L"\xE73E" : L"\xE710",
                            pulse::l10n::Get(stg_id), IsHovered(vm, HitTestResult::DetailsGitStage));
                if (hit.git_discard.right > hit.git_discard.left) {
                    const Sid dsc_id = d.git_untracked
                        ? (plain ? Sid::GitDeleteUntrackedPlain : Sid::GitDeleteUntrackedGit)
                        : (plain ? Sid::GitDiscardPlain : Sid::GitScDiscard);
                    ghostButton(hit.git_discard, L"\xE7A7", pulse::l10n::Get(dsc_id),
                                IsHovered(vm, HitTestResult::DetailsGitDiscard));
                }
                y += 26.0f * s + 8.0f * s;
            }

            if (!d.git_preview_lines.empty()) {
                const size_t nlines = (std::min<size_t>)(6, d.git_preview_lines.size());
                const float box_h = 10.0f * s + static_cast<float>(nlines) * 16.0f * s;
                const D2D1_RECT_F box = D2D1::RectF(secL, y, secR, y + box_h);
                if (!controls.Widget(GlassWidget::Card, box, {})) {
                    painter_.FillRoundedRect(box, 12.0f * s, painter_.GlassMode() ? theme.fill_input : theme.surface_card);
                    painter_.StrokeRoundedRect(box, 12.0f * s, theme.stroke_card, 1.0f);
                }
                const D2D1_COLOR_F add_bg = dark_ui ? D2D1::ColorF(0x3DD68C, 0.16f) : D2D1::ColorF(0x1F9D55, 0.12f);
                const D2D1_COLOR_F del_bg = dark_ui ? D2D1::ColorF(0xFF6369, 0.16f) : D2D1::ColorF(0xE5484D, 0.11f);
                const D2D1_COLOR_F add_fg = dark_ui ? D2D1::ColorF(0x3DD68C) : D2D1::ColorF(0x1A7F37);
                const D2D1_COLOR_F del_fg = dark_ui ? D2D1::ColorF(0xFF6369) : D2D1::ColorF(0xB42318);
                for (size_t i = 0; i < nlines; ++i) {
                    const auto& ln = d.git_preview_lines[i];
                    const float ly = box.top + 5.0f * s + static_cast<float>(i) * 16.0f * s;
                    const D2D1_RECT_F lrc = D2D1::RectF(box.left + 4.0f * s, ly, box.right - 4.0f * s, ly + 16.0f * s);
                    if (ln.sign == L'+') {
                        MakeBrush(dc, add_bg, brFillHover_);
                        dc->FillRectangle(lrc, brFillHover_.get());
                    } else if (ln.sign == L'-') {
                        MakeBrush(dc, del_bg, brFillHover_);
                        dc->FillRectangle(lrc, brFillHover_.get());
                    }
                    const std::wstring row_txt = std::wstring(1, ln.sign) + L" " + ln.text;
                    text(row_txt, D2D1::RectF(lrc.left + 4.0f * s, lrc.top, lrc.right - 4.0f * s, lrc.bottom),
                         compositor_->SmallFormat(),
                         ln.sign == L'+' ? add_fg : ln.sign == L'-' ? del_fg : theme.text_secondary);
                }
                y += box_h + 8.0f * s;
            }

            if (!d.git_history.empty()) {
                text(pulse::l10n::Get(plain ? Sid::GitFileHistoryPlain : Sid::GitFileHistoryGit),
                     D2D1::RectF(secL, y, hit.git_history.left - 4.0f * s, y + 20.0f * s),
                     compositor_->SmallFormat(), theme.text_secondary);
                {
                    const bool hot = IsHovered(vm, HitTestResult::DetailsGitHistory);
                    const std::wstring exp_lbl = pulse::l10n::Get(plain ? Sid::GitExpandAllPlain : Sid::GitExpandAllGit);
                    std::wstring rendered_exp = exp_lbl;
                    if (const size_t at = rendered_exp.find(L"{n}"); at != std::wstring::npos) {
                        rendered_exp.replace(at, 3, std::to_wstring(d.git_history.size()));
                    }
                    text(rendered_exp, hit.git_history, compositor_->SmallFormat(),
                         hot ? theme.accent_hover : theme.accent, true);
                }
                y += 22.0f * s;
                const size_t hn = (std::min<size_t>)(3, d.git_history.size());
                const std::wstring rst_lbl = pulse::l10n::Get(
                    plain ? Sid::GitHistRestoreFilePlain : Sid::GitHistRestoreFileGit);
                for (size_t i = 0; i < hn; ++i) {
                    const auto& h = d.git_history[i];
                    text(h.subject,
                         D2D1::RectF(secL, y, secR, y + 18.0f * s),
                         compositor_->SmallFormat(), theme.text);
                    const std::wstring sub = (h.author.empty() ? h.hash.substr(0, 7) : h.author) +
                                             (h.time_text.empty() ? L"" : L" · " + h.time_text);
                    text(sub,
                         D2D1::RectF(secL, y + 16.0f * s, hit.git_hist_restore[i].left - 6.0f * s, y + 34.0f * s),
                         compositor_->SmallFormat(), theme.text_secondary);
                    const bool hot_r = IsHovered(vm, HitTestResult::DetailsGitRestore, static_cast<int>(i));
                    text(rst_lbl, hit.git_hist_restore[i], compositor_->SmallFormat(),
                         hot_r ? theme.accent_hover : theme.accent, true);
                    y += 38.0f * s;
                }
            }
            y += 2.0f * s;
            break;
        }
        default: break;
        }
    };
    auto ensureDetailsMono = [&]() -> IDWriteTextFormat* {
        if (!details_mono_format_.get() && compositor_->DwriteFactory()) {
            typography::CreateTextFormat(
                compositor_->DwriteFactory(), {typography::FontRole::Monospace, 11.5f * s}, &details_mono_format_);
            if (details_mono_format_.get()) {
                details_mono_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                details_mono_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
        }
        return details_mono_format_.get() ? details_mono_format_.get() : compositor_->SmallFormat();
    };
    const auto drawExtensionSection = [&](const DetailsExtensionSectionView& sec) {
        float iy = y;
        for (const auto& row : sec.rows) {
            text(row.label, D2D1::RectF(secL, iy, secL + secKeyW, iy + 18.0f * s),
                 compositor_->SmallFormat(), theme.text_secondary);
            const D2D1_COLOR_F valColor = ExtensionToneInk(row.tone, theme, theme.text);
            IDWriteTextFormat* valFmt = row.monospace ? ensureDetailsMono() : compositor_->SmallFormat();
            text(row.value, D2D1::RectF(secL + secKeyW + 4.0f * s, iy, secR, iy + 18.0f * s),
                 valFmt, valColor);
            iy += 18.0f * s;
        }
        y = iy + 8.0f * s;
    };

    if (d.multi_count <= 1 && d.strip_layout) {
        // Bottom strip: each section at the place LayoutDetailsPanel gave it,
        // a caption over its rows; hairlines between the columns.
        const float colTop = hit.strip_divider_y + 12.0f * s - d.scroll_y * s;
        float colsBottom = colTop;
        for (const auto& box : hit.strip_sections) colsBottom = std::max(colsBottom, box.bottom);
        MakeBrush(dc, theme.stroke_divider, brStrokeDivider_);
        for (const auto& box : hit.strip_sections) {
            if (box.left > panel.left + pad + 1.0f && box.top <= colTop + 0.5f) {
                const float gx = std::floor(box.left - 14.0f * s) + 0.5f;
                dc->FillRectangle(D2D1::RectF(gx - 0.5f, colTop + 2.0f * s, gx + 0.5f, colsBottom - 10.0f * s),
                                  brStrokeDivider_.get());
            }
        }
        for (size_t i = 0; i < hit.strip_sections.size(); ++i) {
            const D2D1_RECT_F& box = hit.strip_sections[i];
            const int id = hit.strip_section_ids[i];
            secL = box.left;
            secR = box.right;
            secKeyW = std::min(76.0f * s, (box.right - box.left) * 0.34f);   // labels are short
            if (IsDetailsExtensionSectionId(id)) {
                for (const auto& sec : d.extension_sections) {
                    if (sec.section_id != id) continue;
                    text(sec.title, D2D1::RectF(secL, box.top, secR, box.top + 20.0f * s),
                         compositor_->SmallFormat(), theme.accent);
                    y = box.top + 24.0f * s;
                    drawExtensionSection(sec);
                    break;
                }
                continue;
            }
            for (const auto& def : kDetailsSections) {
                if (def.id != id) continue;
                text(pulse::l10n::Get(def.label), D2D1::RectF(secL, box.top, secR, box.top + 20.0f * s),
                     compositor_->SmallFormat(), theme.accent);
            }
            y = box.top + 24.0f * s;
            drawSection(id);
        }
    } else if (d.multi_count <= 1) {
        for (const auto& def : kDetailsSections) {
            if (def.id == 5 && d.git_branch_text.empty()) continue;   // not in a repository
            // Section separator (matches the 8 DIP gap in LayoutDetailsPanel).
            y += 8.0f * s;
            MakeBrush(dc, theme.stroke_card, brStrokeCard_);
            FillRect(dc, brStrokeCard_.get(), panel.left + pad, y - 4.5f * s,
                     panel.right - panel.left - pad * 2.0f, 1.0f);
            section(pulse::l10n::Get(def.label).c_str(), y, def.id);
            y += 28.0f * s;
            if ((d.collapsed_mask >> def.id) & 1u) { y += 6.0f * s; continue; }
            drawSection(def.id);
        }
        for (const auto& sec : d.extension_sections) {
            if (sec.rows.empty()) continue;
            y += 8.0f * s;
            MakeBrush(dc, theme.stroke_card, brStrokeCard_);
            FillRect(dc, brStrokeCard_.get(), panel.left + pad, y - 4.5f * s,
                     panel.right - panel.left - pad * 2.0f, 1.0f);
            section(sec.title.c_str(), y, sec.section_id);
            y += 28.0f * s;
            if (sec.collapsed) { y += 6.0f * s; continue; }
            drawExtensionSection(sec);
        }
    }
    if (stripClip) dc->PopAxisAlignedClip();
    if (sweeping) {
        dc->SetTransform(sweep_saved);
        dc->PopLayer();
    }
    if (edge_fade.get()) dc->PopLayer();
    dc->PopAxisAlignedClip();
    dc->PopAxisAlignedClip();
}

float MainRenderer::DetailsContentHeightDip(const WindowViewModel& vm, float w, float h) {
    const D2D1_RECT_F card = DetailsPanelRect(w, h);
    if (card.right - card.left <= 1.0f) return 0.0f;
    const bool bottom = DetailsAtBottom();
    DetailsPanelView info_view;
    const DetailsPanelView& d = DetailsInfoView(vm.details, bottom, info_view);
    const D2D1_RECT_F panel = DetailsSplitOf(card, vm.details).info;
    DetailsHitRects hit;
    LayoutDetailsPanel(panel, scale_, d,
                       compositor_ ? compositor_->DwriteFactory() : nullptr,
                       compositor_ ? compositor_->SmallFormat() : nullptr,
                       compositor_, bottom ? 0.0f : DetailsPreviewHeight(panel, scale_, d.preview_expansion, d, InlineCommands()), hit);
    return hit.content_height_dip;
}

} // namespace pulse::ui
