#include "../common/windows_compat.h"
#include "glass_segments.h"
#include "ui_renderer.h"
#include "ui_renderer_internal.h"
#include "../common/localization.h"
#include "typography.h"

#include <algorithm>
#include <cmath>

// Settings > 系统右键菜单 (page 6). Geometry and texts: settings_sysctx_layout.h;
// data: app::SystemCtxModel.
namespace pulse::ui {

namespace {

bool IsDark(const Theme& theme) {
    return theme.bg.r * 0.30f + theme.bg.g * 0.59f + theme.bg.b * 0.11f < 0.5f;
}

} // namespace

// The fixture calls this same geometry decision; keep the title's 120 DIP
// minimum independent of localized status width and nested-row indentation.
bool SystemCtxReadOnlyStatusGeometry(float text_left, float note_right, float note_width,
                                     float scale, float& badge_right) {
    badge_right = note_right - note_width - 30 * scale;
    if (badge_right - 6 * scale - text_left >= 120 * scale) return false;
    badge_right = note_right;
    return true;
}

IDWriteTextFormat* MainRenderer::SysCtxTitleFormat() {
    const float s = scale_;
    if (sysctx_title_scale_ != s || !sysctx_title_format_.get()) {
        sysctx_title_format_.reset();
        typography::CreateTextFormat(compositor_->DwriteFactory(),
            {typography::FontRole::Text, 13.0f * s, DWRITE_FONT_WEIGHT_SEMI_BOLD}, &sysctx_title_format_);
        if (sysctx_title_format_.get()) sysctx_title_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        sysctx_stat_format_.reset();
        typography::CreateTextFormat(compositor_->DwriteFactory(),
            {typography::FontRole::Text, 22.0f * s, DWRITE_FONT_WEIGHT_SEMI_BOLD}, &sysctx_stat_format_);
        if (sysctx_stat_format_.get()) sysctx_stat_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        sysctx_title_scale_ = s;
    }
    return sysctx_title_format_.get() ? sysctx_title_format_.get() : compositor_->TextFormat();
}

// The two layer cards (context_menu_mockup.html, 范围卡片): a small scene of where the
// menu shows, its name, one line, and three facts (when it takes effect, permission,
// undo). The current one has an accent ring and a check; the other is the way there.
void MainRenderer::DrawCtxLayerCards(const D2D1_RECT_F& pulse, const D2D1_RECT_F& system, bool system_current,
                                     bool other_hovered, int system_pending, const Theme& theme) {
    using I = l10n::StringId;
    const float s = scale_;
    const bool dark = IsDark(theme);
    const D2D1_COLOR_F track = WithAlpha(theme.text, dark ? 0.06f : 0.05f);
    const D2D1_COLOR_F faint = WithAlpha(theme.text_secondary, 0.45f);
    IDWriteTextFormat* title_format = SysCtxTitleFormat();
    if (painter_.GlassWorkspace()) {
        const auto track_rect = D2D1::RectF(pulse.left, pulse.top, system.right, system.bottom);
        // Straight on the settings pane the kit declines glass on glass; the
        // switch must still read as a pill track with a selected plate.
        // Liquid glass: the whole library lg::Segmented; pending system entries are its count bead.
        const D2D1_RECT_F layer_cells[2] = {pulse, system};
        if (NativeSegments(glass_style_, layer_cells, 2, system_current ? 1 : 0, [&](int i) {
                SegmentItem item{std::wstring(l10n::Get(i ? I::CtxLayerSystemTitle : I::CtxLayerPulseTitle))};
                if (i == 1 && system_pending > 0) {
                    item.badge = std::to_wstring(system_pending);
                    item.badge_tint = theme.accent;
                }
                return item;
            }, true, &track_rect))
            return;
        {
            painter_.DrawSegmentedTrack(track_rect);
            DrawSettingsSegmentPlate(150000, system_current ? 1 : 0, system_current ? system : pulse);
        }
        if (other_hovered) glass_style_.Draw(GlassPart::Hover, system_current ? pulse : system);
        auto label = [&](D2D1_RECT_F r, I id, bool selected, int pending) {
            if (pending > 0) {
                const auto n = std::to_wstring(pending);
                const float width = (std::max)(28 * s, painter_.MeasureBadgeWidth(n));
                const float mid = (r.top + r.bottom) * 0.5f;
                r.right -= 8 * s;
                glass_style_.Widget(GlassWidget::Count, D2D1::RectF(r.right-width, mid-10*s, r.right, mid+10*s),
                                    {}, theme.accent, 0, 0, n);
                r.right -= width;
            }
            painter_.DrawText(l10n::Get(id), r, selected ? title_format : compositor_->TextFormat(),
                              selected ? theme.text : theme.text_secondary, glass::HorizontalAlignment::Center);
        };
        label(pulse, I::CtxLayerPulseTitle, !system_current, 0);
        label(system, I::CtxLayerSystemTitle, system_current, system_pending);
        return;
    }
    // Scene in a 96x64 box: shapes in that grid, scaled to `box`.
    auto scene = [&](const D2D1_RECT_F& box, bool windows, bool current) {
        const float u = (box.right - box.left) / 96.0f;
        auto rect = [&](float x, float y, float w, float h) { return D2D1::RectF(box.left + x * u, box.top + y * u, box.left + (x + w) * u, box.top + (y + h) * u); };
        auto bar = [&](float x, float y, float w, D2D1_COLOR_F c) { painter_.FillRoundedRect(rect(x, y, w, 3.5f), 1.75f * u, c); };
        painter_.FillRoundedRect(box, 9 * s, current ? WithAlpha(theme.accent, dark ? 0.16f : 0.09f) : track);
        auto window = [&](float x, float y, float w, float h) {
            painter_.FillRoundedRect(rect(x, y, w, h), 4.5f * u, theme.surface_flyout);
            painter_.StrokeRoundedRect(rect(x, y, w, h), 4.5f * u, theme.stroke_divider, 1);
        };
        auto menu = [&](float x, float y, float w, bool accent_first) {
            painter_.FillRoundedRect(rect(x, y, w, 27), 4 * u, theme.surface_flyout);
            painter_.StrokeRoundedRect(rect(x, y, w, 27), 4 * u, WithAlpha(theme.text, dark ? 0.16f : 0.12f), 1);
            painter_.FillRoundedRect(rect(x + 3, y + 3, w - 6, 6), 2 * u, accent_first ? WithAlpha(theme.accent, 0.85f) : faint);
            bar(x + 3, y + 12, w - 12, faint);
            bar(x + 3, y + 19, w - 9, faint);
        };
        if (!windows) {
            // Pulse's own window (its dark title strip) with its menu open.
            window(8, 9, 58, 44);
            painter_.FillRoundedRect(rect(8, 9, 58, 9), 4.5f * u, D2D1::ColorF(0x2B2B2B));
            painter_.FillRoundedRect(rect(8, 14, 58, 4), 0, D2D1::ColorF(0x2B2B2B));
            painter_.FillRoundedRect(rect(11.5f, 11.5f, 4, 4), 1 * u, D2D1::ColorF(0x8CC2B1));
            bar(13, 23, 18, faint); bar(13, 29, 26, WithAlpha(theme.accent, 0.55f)); bar(13, 35, 22, faint); bar(13, 41, 16, faint);
            menu(46, 27, 40, true);
        } else {
            // The desktop, File Explorer and another app, sharing one menu.
            painter_.FillRoundedRect(rect(6, 30, 44, 28), 4 * u, WithAlpha(D2D1::ColorF(0x3E7BD6), 0.85f));
            window(14, 7, 44, 30);
            painter_.FillRoundedRect(rect(19, 19, 12, 8), 1.5f * u, D2D1::ColorF(0xF2C14E));
            bar(34, 21, 18, faint); bar(34, 27, 13, faint);
            window(62, 5, 28, 22);
            painter_.FillRoundedRect(rect(66, 10, 8, 8), 2 * u, WithAlpha(D2D1::ColorF(0x7B5CC4), 0.75f));
            bar(77, 11, 9, faint);
            menu(46, 31, 42, false);
        }
    };
    struct Fact { StoreIcon icon; I text; };
    auto layer = [&](const D2D1_RECT_F& r, bool windows, bool current, bool hover, int pending) {
        if (r.right <= r.left) return;
        const D2D1_COLOR_F fill = current ? MixColor(theme.surface_card, theme.accent, dark ? 0.08f : 0.05f)
                                : hover ? theme.fill_input_hover : theme.fill_input;
        painter_.FillRoundedRect(r, 12 * s, fill);
        if (current) painter_.StrokeRoundedRect(D2D1::RectF(r.left + 0.75f * s, r.top + 0.75f * s, r.right - 0.75f * s, r.bottom - 0.75f * s),
                                                12 * s, theme.accent, 1.5f * s);
        else painter_.StrokeRoundedRect(r, 12 * s, hover ? WithAlpha(theme.text, dark ? 0.16f : 0.14f) : theme.stroke_card, 1);
        const float mid = (r.top + r.bottom) * 0.5f;
        // The scene shrinks away on narrow cards; the text keeps its room.
        const bool room = r.right - r.left >= 360 * s;
        const auto box = D2D1::RectF(r.left + 12 * s, mid - 32 * s, r.left + 108 * s, mid + 32 * s);
        if (room) scene(box, windows, current);
        const float tx = room ? box.right + 16 * s : r.left + 16 * s;
        // Top right: the pending changes, then the check of the current card.
        float right = r.right - 12 * s;
        if (current) {
            const auto tick = D2D1::RectF(right - 18 * s, r.top + 10 * s, right, r.top + 28 * s);
            painter_.FillRoundedRect(tick, 9 * s, theme.accent);
            DrawStoreIcon(compositor_->Dc(), StoreIcon::Check, D2D1::RectF(tick.left + 4 * s, tick.top + 4 * s, tick.right - 4 * s, tick.bottom - 4 * s),
                          theme.accent_text, 1.6f);
            right = tick.left - 6 * s;
        }
        if (pending > 0) {
            std::wstring text = l10n::Get(I::CtxLayerPending);
            if (const auto at = text.find(L"{n}"); at != std::wstring::npos) text.replace(at, 3, std::to_wstring(pending));
            glass::BadgeSpec badge{};
            badge.text = text;
            badge.kind = glass::BadgeKind::Accent;
            const float bw = painter_.MeasureBadgeWidth(text);
            badge.bounds = D2D1::RectF(right - bw, r.top + 8 * s, right, r.top + 30 * s);
            painter_.DrawBadge(badge);
            right = badge.bounds.left - 6 * s;
        }
        painter_.DrawText(l10n::Get(windows ? I::CtxLayerSystemTitle : I::CtxLayerPulseTitle),
                          D2D1::RectF(tx, r.top + 12 * s, right, r.top + 34 * s), title_format,
                          current ? (dark ? MixColor(theme.accent, D2D1::ColorF(0xFFFFFF), 0.3f) : theme.accent) : theme.text);
        painter_.DrawText(l10n::Get(windows ? I::CtxLayerSystemWhat : I::CtxLayerPulseWhat),
                          D2D1::RectF(tx, r.top + 33 * s, r.right - 12 * s, r.top + 51 * s), compositor_->SmallFormat(),
                          theme.text_secondary);
        // Facts: chips on one line, as many as fit.
        static constexpr Fact pulse_facts[] = {{StoreIcon::Sparkle, I::CtxFactInstant}, {StoreIcon::Check, I::CtxFactNoAdmin},
                                               {StoreIcon::Undo, I::CtxFactRestore}};
        static constexpr Fact system_facts[] = {{StoreIcon::Check, I::CtxFactApply}, {StoreIcon::Shield, I::CtxFactBackup},
                                                {StoreIcon::Lock, I::CtxFactAdmin}};
        float x = tx;
        const float cy = r.top + 58 * s;
        for (const auto& fact : windows ? system_facts : pulse_facts) {
            const auto& text = l10n::Get(fact.text);
            const float w = 8 * s + 12 * s + 5 * s + CellTextWidth(text, true) + 8 * s;
            if (x + w > r.right - 12 * s) break;
            const auto chip = D2D1::RectF(x, cy, x + w, cy + 22 * s);
            painter_.FillRoundedRect(chip, 6 * s, current ? theme.surface_card : track);
            if (current) painter_.StrokeRoundedRect(chip, 6 * s, theme.stroke_card, 1);
            DrawStoreIcon(compositor_->Dc(), fact.icon, D2D1::RectF(chip.left + 8 * s, cy + 5 * s, chip.left + 20 * s, cy + 17 * s),
                          theme.text_secondary, 1.2f);
            painter_.DrawText(text, D2D1::RectF(chip.left + 25 * s, chip.top, chip.right - 4 * s, chip.bottom),
                              compositor_->SmallFormat(), theme.text_secondary);
            x = chip.right + 6 * s;
        }
    };
    layer(pulse, false, !system_current, system_current && other_hovered, 0);
    layer(system, true, system_current, !system_current && other_hovered, system_pending);
}

void MainRenderer::DrawSettingsSysCtx(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme) {
    using H = HitTestResult;
    const auto l = MakeSettingsLayout(vm, rect, scale_, title_bar_height_, status_height_, &painter_);
    const SysCtxLayout& o = l.sysctx;
    const SysCtxView* v = vm.settings_sysctx.get();
    const float s = scale_;
    auto* dc = compositor_->Dc();
    const bool dark = IsDark(theme);
    const D2D1_COLOR_F amber = dark ? D2D1::ColorF(0xE8B04A) : D2D1::ColorF(0xB7791F);
    const D2D1_COLOR_F red = dark ? D2D1::ColorF(0xE6716B) : D2D1::ColorF(0xC2413A);
    const D2D1_COLOR_F green = dark ? D2D1::ColorF(0x5CC489) : D2D1::ColorF(0x2E8B57);
    const D2D1_COLOR_F subtle = WithAlpha(theme.text, dark ? 0.06f : 0.05f);
    const bool ready = v && v->state == SysCtxView::State::Ready;
    IDWriteTextFormat* title_format = SysCtxTitleFormat();
    IDWriteTextFormat* stat_format = sysctx_stat_format_.get() ? sysctx_stat_format_.get() : title_format;
    auto hovered = [&](int index) { return IsHovered(vm, H::SettingsSysCtx, index); };
    auto button = [&](const D2D1_RECT_F& r, std::wstring_view text, std::wstring_view glyph, int hit, bool enabled,
                      glass::ButtonKind kind = glass::ButtonKind::Standard) {
        if (r.right <= r.left) return;
        glass::ControlState state{};
        state.enabled = enabled;
        state.hovered = enabled && hovered(hit);
        // The stock button glyph is 20 px beside 14 px text; on this page's
        // text buttons it is drawn text-sized in the same slot instead.
        const bool small_glyph = !glyph.empty() && !text.empty() && kind == glass::ButtonKind::Standard;
        glass::ButtonSpec spec{r, text, glyph, kind, state};
        spec.skip_glyph = small_glyph;
        painter_.DrawButton(spec);
        if (small_glyph) {
            const float mid = (r.top + r.bottom) * 0.5f;
            DrawIconText(r.left + 8 * s, mid - 10 * s, 20 * s, 20 * s, std::wstring(glyph), L"",
                         enabled ? theme.text : theme.text_disabled, 0.72f);
        }
    };
    const bool glass = painter_.GlassWorkspace();
    auto card = [&](const D2D1_RECT_F& r, float radius = 10.0f) {
        if (glass && glass_style_.Widget(GlassWidget::Sheet, r, {})) return;
        painter_.FillRoundedRect(r, radius * s, theme.fill_input);
        painter_.StrokeRoundedRect(r, radius * s, theme.stroke_card, 1);
    };
    auto icon_box = [&](const D2D1_RECT_F& box, const std::wstring& path, const wchar_t* glyph, float opacity,
                        bool plate = true) {
        if (plate) painter_.FillRoundedRect(box, 7 * s, subtle);
        const float pad = (box.right - box.left) * 0.15f;
        const auto inner = D2D1::RectF(box.left + pad, box.top + pad, box.right - pad, box.bottom - pad);
        bool drew = false;
        if (!path.empty()) {
            const size_t slash = path.find_last_of(L"\\/");
            drew = icon_cache_.Draw(dc, inner, path, slash == std::wstring::npos ? path : path.substr(slash + 1), false,
                                    FILE_ATTRIBUTE_NORMAL, opacity);
        }
        if (!drew)
            DrawIconText(inner.left, inner.top, inner.right - inner.left, inner.bottom - inner.top, glyph, L"",
                         WithAlpha(theme.text_secondary, opacity), 0.8f);
    };
    auto divider = [&](float x0, float x1, float y0) {
        if (glass && glass_style_.Widget(GlassWidget::Divider, D2D1::RectF(x0, y0-s, x1, y0+s), {})) return;
        painter_.FillRoundedRect(D2D1::RectF(x0, y0, x1, y0 + 1), 0, theme.stroke_divider);
    };

    // ---- header -------------------------------------------------------------
    painter_.DrawWrappedCaption(sysctx_text::Intro(), D2D1::Point2F(o.intro.left, o.intro.top + 6 * s),
                                o.intro.right - o.intro.left, theme.text_secondary);
    // Page commands: quiet caption-sized buttons, a fill only under the pointer.
    auto head_button = [&](const D2D1_RECT_F& r, std::wstring_view text, const wchar_t* glyph, int hit, bool enabled) {
        if (r.right <= r.left) return;
        if (glass) glass_style_.Widget(GlassWidget::Button, r, {.enabled = enabled, .hovered = enabled && hovered(hit)});
        else if (enabled && hovered(hit)) painter_.FillRoundedRect(r, 6 * s, theme.fill_hover);
        const D2D1_COLOR_F color = enabled ? theme.text_secondary : theme.text_disabled;
        const float mid = (r.top + r.bottom) * 0.5f;
        DrawIconText(r.left + 6 * s, mid - 8 * s, 16 * s, 16 * s, glyph, L"", color, 0.62f);
        painter_.DrawText(text, D2D1::RectF(r.left + 24 * s, r.top, r.right - 4 * s, r.bottom), compositor_->SmallFormat(),
                          color);
    };
    button(o.tree_button, l10n::Get(l10n::StringId::ContextTreeTitle), L"\xE8A5", kSysCtxTree, true);
    button(o.extension_button, l10n::Get(l10n::StringId::ContextTreeOtherType), L"\xE8A5", kSysCtxOtherType, ready);
    painter_.DrawWrappedCaption(l10n::Get(l10n::StringId::ContextTreeScope),
        D2D1::Point2F(o.tree_note.left, o.tree_note.top),
        o.tree_note.right - o.tree_note.left, theme.text_secondary);
    head_button(o.undo, sysctx_text::Undo(), L"\xE7A7", kSysCtxUndo, ready && v->undo_steps > 0);
    head_button(o.log, sysctx_text::Log(), L"\xE81C", kSysCtxLog, true);
    head_button(o.restore, sysctx_text::RestoreAll(), L"\xE777", kSysCtxRestoreAll, ready && v->undo_steps > 0);

    // ---- layer cards ----------------------------------------------------------
    DrawCtxLayerCards(o.local_card, o.system_card, true, hovered(kSysCtxLocalLayer), v ? v->pending : 0, theme);
    if (!v) return;

    // ---- result of the last batch --------------------------------------------
    if (o.notice.right > o.notice.left) {
        const D2D1_COLOR_F tone = v->message_error ? red : green;
        painter_.FillRoundedRect(o.notice, 8 * s, WithAlpha(tone, 0.10f));
        painter_.StrokeRoundedRect(o.notice, 8 * s, WithAlpha(tone, 0.35f), 1);
        DrawIconText(o.notice.left + 12 * s, o.notice.top + 12 * s, 16 * s, 16 * s,
                     v->message_error ? L"\xE783" : L"\xE73E", L"", tone, 0.8f);
        painter_.DrawText(v->message, D2D1::RectF(o.notice.left + 38 * s, o.notice.top, o.notice.right - 12 * s,
                                                  o.notice.bottom),
                          compositor_->TextFormat(), theme.text);
    }

    // ---- details (side panel or under the selected row) -----------------------
    auto draw_detail = [&](const SysCtxRowView& row) {
        const SysCtxDetailLayout& d = o.detail;
        if (d.bounds.bottom <= d.bounds.top) return;
        const bool inline_head = !o.wide;  // the row above already shows icon and name
        if (!inline_head) {
            const float hm = d.head.top + 16 * s;
            icon_box(D2D1::RectF(d.head.left, hm - 14 * s, d.head.left + 28 * s, hm + 14 * s), row.icon_path, row.glyph,
                     1.0f, false);
            painter_.DrawText(row.title, D2D1::RectF(d.head.left + 38 * s, d.head.top, d.head.right, d.head.top + 30 * s),
                              title_format, row.missing ? red : theme.text);
        }
        painter_.DrawText(row.kind_label,
                          D2D1::RectF(d.head.left, inline_head ? d.head.top : d.head.top + 30 * s, d.head.right, d.head.bottom),
                          compositor_->SmallFormat(), theme.text_secondary);
        const std::wstring values[4] = {row.registry, row.file, row.publisher, sysctx_text::Permission(row)};
        for (size_t i = 0; i < 4; ++i) {
            const auto& r = d.kv[i];
            painter_.DrawText(sysctx_text::Key(static_cast<int>(i)), D2D1::RectF(r.left, r.top, r.left + 64 * s, r.top + 18 * s),
                              compositor_->SmallFormat(), theme.text_secondary);
            const D2D1_COLOR_F tone = i == 3 ? (row.machine ? amber : green) : (i == 1 && row.missing ? red : theme.text);
            painter_.DrawWrappedCaption(values[i].empty() ? L"—" : values[i], D2D1::Point2F(r.left + 74 * s, r.top),
                                        r.right - r.left - 74 * s, tone);
        }
        divider(d.switch_row.left, d.switch_row.right, d.switch_row.top);
        const float sm = (d.switch_row.top + d.switch_row.bottom) * 0.5f;
        painter_.DrawText(sysctx_text::EnabledTitle(), D2D1::RectF(d.switch_row.left, sm - 18 * s, d.switch_row.right - 60 * s, sm + 1 * s),
                          compositor_->TextFormat(), theme.text);
        painter_.DrawText(sysctx_text::EnabledCaption(), D2D1::RectF(d.switch_row.left, sm + 1 * s, d.switch_row.right - 60 * s, sm + 18 * s),
                          compositor_->SmallFormat(), theme.text_secondary);
        if (d.toggle.right > d.toggle.left) {
            glass::ControlState state{};
            state.checked = row.on;
            state.enabled = ready;
            state.hovered = ready && hovered(kSysCtxDetailSwitch);
            painter_.DrawSwitch(d.toggle, L"", state);
        } else {
            const wchar_t* why = row.locked ? (row.system_owned ? sysctx_text::SystemOwned() : sysctx_text::Protected())
                                            : sysctx_text::ReadOnly();
            const float w = CellTextWidth(why, true);
            painter_.DrawText(why, D2D1::RectF(d.switch_row.right - w - 2 * s, d.switch_row.top, d.switch_row.right + 2 * s,
                                               d.switch_row.bottom),
                              compositor_->SmallFormat(), theme.text_secondary);
            DrawIconText(d.switch_row.right - w - 22 * s, sm - 8 * s, 16 * s, 16 * s, L"\xE72E", L"", theme.text_secondary, 0.7f);
        }
        if (d.pulse_row.bottom > d.pulse_row.top) {
            divider(d.pulse_row.left, d.pulse_row.right, d.pulse_row.top);
            const float pm = (d.pulse_row.top + d.pulse_row.bottom) * 0.5f;
            painter_.DrawText(sysctx_text::PulseShownTitle(),
                              D2D1::RectF(d.pulse_row.left, pm - 18 * s, d.pulse_row.right - 60 * s, pm + 1 * s),
                              compositor_->TextFormat(), theme.text);
            painter_.DrawText(sysctx_text::PulseShownCaption(),
                              D2D1::RectF(d.pulse_row.left, pm + 1 * s, d.pulse_row.right - 60 * s, pm + 18 * s),
                              compositor_->SmallFormat(), theme.text_secondary);
            glass::ControlState state{};
            state.checked = row.pulse == 1;
            state.hovered = hovered(kSysCtxDetailPulse);
            painter_.DrawSwitch(d.pulse_toggle, L"", state);
        }
        painter_.FillRoundedRect(d.method, 7 * s, subtle);
        painter_.DrawWrappedCaption(row.method, D2D1::Point2F(d.method.left + 10 * s, d.method.top + 8 * s),
                                    d.method.right - d.method.left - 20 * s, theme.text_secondary);
        button(d.copy, sysctx_text::CopyKey(), L"\xE8C8", kSysCtxDetailCopy, row.registry_copyable);
        button(d.folder, sysctx_text::OpenFolder(), L"\xE838", kSysCtxDetailFolder, row.registry_copyable);
        button(d.remove, row.deleting ? sysctx_text::KeepLeftover() : sysctx_text::DeleteLeftover(),
               row.deleting ? L"\xE7A7" : L"\xE74D", kSysCtxDetailDelete, ready);
    };

    // ---- scene list ------------------------------------------------------------
    if (o.scenes_card.right > o.scenes_card.left) {
        card(o.scenes_card);
        for (size_t g = 0; g < o.groups.size(); ++g) {
            const auto& r = o.groups[g];
            if (r.bottom <= r.top) continue;
            painter_.DrawText(sysctx_text::Group(static_cast<int>(g)), D2D1::RectF(r.left + 10 * s, r.top + 6 * s, r.right, r.bottom),
                              compositor_->SmallFormat(), theme.text_secondary);
        }
        // 概览 row above the groups (the prototype's home scene).
        if (o.overview_row.right > o.overview_row.left) {
            const auto& r = o.overview_row;
            if (glass && v->overview.shown) {
                glass_style_.Draw(GlassPart::Selected, r);
                DrawNavSelectionDrop(compositor_->Dc(), r, 0.0f, theme.accent, theme.text.g > 0.5f, s, 3.0f, 3.0f);
            }
            else if (v->overview.shown) {
                painter_.FillRoundedRect(r, 6 * s, theme.fill_selected);
                painter_.FillRoundedRect(D2D1::RectF(r.left, r.top + 8 * s, r.left + 3 * s, r.bottom - 8 * s), 1.5f * s, theme.accent);
            } else if (hovered(kSysCtxOverview)) {
                painter_.FillRoundedRect(r, 6 * s, theme.fill_hover);
            }
            const float mid = (r.top + r.bottom) * 0.5f;
            DrawIconText(r.left + 10 * s, mid - 8 * s, 16 * s, 16 * s, L"\xE80F", L"", theme.text_secondary, 0.75f);
            painter_.DrawText(sysctx_text::Overview(), D2D1::RectF(r.left + 36 * s, r.top, r.right - 10 * s, r.bottom),
                              compositor_->TextFormat(), theme.text);
        }
        for (size_t i = 0; i < o.scenes.size() && i < v->scenes.size(); ++i) {
            const auto& r = o.scenes[i];
            const auto& scene = v->scenes[i];
            const bool active = !v->overview.shown && static_cast<int>(i) == v->scene;
            if (glass && active) {
                glass_style_.Draw(GlassPart::Selected, r);
                DrawNavSelectionDrop(compositor_->Dc(), r, 0.0f, theme.accent, theme.text.g > 0.5f, s, 3.0f, 3.0f);
            }
            else if (active) {
                painter_.FillRoundedRect(r, 6 * s, theme.fill_selected);
                painter_.FillRoundedRect(D2D1::RectF(r.left, r.top + 8 * s, r.left + 3 * s, r.bottom - 8 * s), 1.5f * s, theme.accent);
            } else if (hovered(kSysCtxSceneBase + static_cast<int>(i))) {
                painter_.FillRoundedRect(r, 6 * s, theme.fill_hover);
            }
            const float mid = (r.top + r.bottom) * 0.5f;
            DrawIconText(r.left + 10 * s, mid - 8 * s, 16 * s, 16 * s, scene.glyph, L"", theme.text_secondary, 0.75f);
            // "31 · 3": the switched-off count in amber, like the prototype.
            const std::wstring off = scene.disabled > 0 ? L" · " + std::to_wstring(scene.disabled) : std::wstring();
            const std::wstring count = std::to_wstring(scene.count);
            float cr = r.right - 10 * s;
            if (scene.pending) {
                painter_.FillRoundedRect(D2D1::RectF(cr - 6 * s, mid - 3 * s, cr, mid + 3 * s), 3 * s, theme.accent);
                cr -= 10 * s;
            }
            if (!off.empty()) {
                const float w = CellTextWidth(off, true);
                painter_.DrawText(off, D2D1::RectF(cr - w - 2 * s, r.top, cr + 2 * s, r.bottom), compositor_->SmallFormat(),
                                  amber, glass::HorizontalAlignment::Right);
                cr -= w;
            }
            const float cw = CellTextWidth(count, true);
            painter_.DrawText(count, D2D1::RectF(cr - cw - 2 * s, r.top, cr + 2 * s, r.bottom), compositor_->SmallFormat(),
                              theme.text_secondary, glass::HorizontalAlignment::Right);
            painter_.DrawText(scene.label, D2D1::RectF(r.left + 36 * s, r.top, cr - cw - 6 * s, r.bottom),
                              compositor_->TextFormat(), theme.text);
        }
    }

    // ---- entry list ---------------------------------------------------------------
    if (o.list_card.right > o.list_card.left) {
        if (!glass || !v->overview.shown) card(o.list_card);
        const auto& h = o.list_head;
        const std::wstring head_title = v->overview.shown ? std::wstring(sysctx_text::Overview()) : v->scene_title;
        const std::wstring head_keys = v->overview.shown ? sysctx_text::OverviewKey(*v) : v->scene_keys;
        const float title_w = CellTextWidth(head_title, false) * 1.08f + 4 * s;
        painter_.DrawText(head_title, D2D1::RectF(h.left + 14 * s, h.top, h.left + 14 * s + title_w, h.bottom),
                          title_format, theme.text);
        const float keys_right = (o.clean.right > o.clean.left ? o.clean.left : o.refresh.left) - 8 * s;
        painter_.DrawText(head_keys, D2D1::RectF(h.left + 24 * s + title_w, h.top, keys_right, h.bottom),
                          compositor_->SmallFormat(), theme.text_secondary);
        button(o.clean, sysctx_text::Clean(v->leftovers), L"\xE74D", kSysCtxClean, ready);
        {
            glass::ControlState state{};
            state.enabled = ready;
            state.hovered = ready && hovered(kSysCtxRefresh);
            painter_.DrawButton({o.refresh, {}, L"\xE72C", glass::ButtonKind::Transparent, state, true});
        }
        divider(h.left, h.right, h.bottom);
        auto chip = [&](const D2D1_RECT_F& r, const std::wstring& text, bool on, int hit, float radius) {
            const bool hover = hovered(hit);
            painter_.FillRoundedRect(r, radius, on ? WithAlpha(theme.accent, 0.16f) : hover ? theme.fill_hover
                                                                                            : WithAlpha(theme.text, 0.0f));
            painter_.StrokeRoundedRect(r, radius, on ? WithAlpha(theme.accent, 0.55f) : theme.stroke_card, 1);
            painter_.DrawText(text, r, compositor_->SmallFormat(), on ? theme.text : theme.text_secondary,
                              glass::HorizontalAlignment::Center);
        };
        for (size_t f = 0; f < o.filters.size(); ++f)
            chip(o.filters[f], sysctx_text::Chip(*v, static_cast<int>(f)), static_cast<int>(f) == v->filter,
                 kSysCtxFilterBase + static_cast<int>(f), 13 * s);
        if (!o.subs.empty()) {
            const auto& first = o.subs.front();
            painter_.DrawText(sysctx_text::SubLabel(v->scene == 11),
                              D2D1::RectF(h.left + 12 * s, first.top, first.left, first.bottom), compositor_->SmallFormat(),
                              theme.text_secondary);
            for (size_t i = 0; i < o.subs.size() && i < v->subs.size(); ++i)
                chip(o.subs[i], v->subs[i], static_cast<int>(i) == v->sub, kSysCtxSubBase + static_cast<int>(i), 6 * s);
        }
        divider(h.left, h.right, o.rows_top.top);

        if (v->overview.shown) {
            // ---- 概览 cards ----
            const SysCtxOverview& ov = v->overview;
            const SysCtxOverviewLayout& g = o.overview;
            const D2D1_COLOR_F tile = D2D1::ColorF(0, 0, 0, dark ? 0.18f : 0.05f);
            const D2D1_COLOR_F violet = dark ? D2D1::ColorF(0xC9B8FF) : D2D1::ColorF(0x6B4FBB);
            const D2D1_COLOR_F salmon = dark ? D2D1::ColorF(0xFFB4AC) : red;
            auto ov_card = [&](const D2D1_RECT_F& r, const wchar_t* title, const wchar_t* caption) {
                if (r.right <= r.left) return;
                if (glass) {
                    if (title) glass_style_.Widget(GlassWidget::Sheet, r, {});
                } else {
                    painter_.FillRoundedRect(r, 10 * s, subtle);
                    painter_.StrokeRoundedRect(r, 10 * s, theme.stroke_card, 1);
                }
                if (!title) return;
                painter_.DrawText(title, D2D1::RectF(r.left + 14 * s, r.top + 12 * s, r.right - 14 * s, r.top + 34 * s),
                                  title_format, theme.text);
                painter_.DrawWrappedCaption(caption, D2D1::Point2F(r.left + 14 * s, r.top + 36 * s), r.right - r.left - 28 * s,
                                            theme.text_secondary);
            };
            auto badge_at = [&](float& right, float mid, std::wstring_view text, glass::BadgeKind kind) {
                const float w = painter_.MeasureBadgeWidth(text);
                glass::BadgeSpec spec;
                spec.bounds = D2D1::RectF(right - w, mid - 10 * s, right, mid + 10 * s);
                spec.text = text;
                spec.kind = kind;
                painter_.DrawBadge(spec);
                right -= w + 6 * s;
            };

            // Stats.
            ov_card(g.stats_card, nullptr, nullptr);
            const int values[4] = {v->disabled, ov.marks, ov.slow, ov.changes};
            const D2D1_COLOR_F tones[4] = {theme.text, violet, salmon, theme.text};
            for (size_t i = 0; i < g.stats.size(); ++i) {
                const auto& r = g.stats[i];
                if (glass) {
                    glass_style_.Widget(GlassWidget::Sheet, r, {});
                    painter_.FillRoundedRect(r, 21*s, WithAlpha(tones[i], dark ? 0.09f : 0.045f));
                } else painter_.FillRoundedRect(r, 8 * s, tile);
                painter_.DrawText(std::to_wstring(values[i]), D2D1::RectF(r.left + 12 * s, r.top + 6 * s, r.right - 8 * s, r.top + 36 * s),
                                  stat_format, tones[i]);
                if (glass) {
                    painter_.DrawWrappedCaption(sysctx_text::Stat(static_cast<int>(i)),
                        {r.left + 12*s, r.top + 32*s}, r.right - r.left - 22*s, theme.text_secondary);
                    continue;
                }
                painter_.DrawText(sysctx_text::Stat(static_cast<int>(i)),
                                  D2D1::RectF(r.left + 12 * s, r.top + 36 * s, r.right - 8 * s, r.bottom - 4 * s),
                                  compositor_->SmallFormat(), theme.text_secondary);
            }

            // 慢扩展排行.
            ov_card(g.slow_card, sysctx_text::SlowTitle(), sysctx_text::SlowCaption());
            if (g.slow_empty.bottom > g.slow_empty.top)
                painter_.DrawText(sysctx_text::SlowEmpty(), g.slow_empty, compositor_->SmallFormat(), theme.text_secondary);
            const uint32_t max_ms = ov.slow_rows.empty() ? 1u : (std::max)(1u, ov.slow_rows.front().ms);
            for (size_t i = 0; i < g.slow_rows.size() && i < ov.slow_rows.size(); ++i) {
                const auto& r = g.slow_rows[i];
                const SysCtxSlowRow& row = ov.slow_rows[i];
                if (i > 0) divider(r.left, r.right, r.top);
                const float mid = (r.top + r.bottom) * 0.5f;
                icon_box(D2D1::RectF(r.left, mid - 14 * s, r.left + 28 * s, mid + 14 * s), row.icon_path, row.glyph,
                         row.on ? 1.0f : 0.5f);
                // Right to left: buttons or the state badge, the time, the bar; the name takes the rest.
                float right = r.right;
                const auto& toggle = g.slow_toggle[i];
                const auto& skip = g.slow_skip[i];
                if (toggle.right > toggle.left) {
                    button(toggle, sysctx_text::TurnOff(), {}, kSysCtxSlowToggleBase + static_cast<int>(i), ready);
                    right = toggle.left - 6 * s;
                }
                if (skip.right > skip.left) {
                    button(skip, sysctx_text::PulseSkip(), {}, kSysCtxSlowSkipBase + static_cast<int>(i), true);
                    right = skip.left - 6 * s;
                }
                if (!row.on)
                    badge_at(right, mid, row.pending ? sysctx_text::Queued() : sysctx_text::Off(),
                             row.pending ? glass::BadgeKind::Accent : glass::BadgeKind::Neutral);
                if (row.pulse_skipped) badge_at(right, mid, sysctx_text::PulseSkipped(), glass::BadgeKind::Neutral);
                const float value_w = 56 * s;
                painter_.DrawText(sysctx_text::Ms(row.ms), D2D1::RectF(right - value_w, r.top, right, r.bottom),
                                  compositor_->SmallFormat(), theme.text_secondary, glass::HorizontalAlignment::Right);
                right -= value_w + 10 * s;
                const float text_left = r.left + 38 * s;
                const float bar_w = std::clamp((right - text_left) * 0.3f, 50 * s, 120 * s);
                const auto track = D2D1::RectF(right - bar_w, mid - 3 * s, right, mid + 3 * s);
                painter_.FillRoundedRect(track, 3 * s, WithAlpha(theme.text, dark ? 0.07f : 0.08f));
                const float fill_w = bar_w * static_cast<float>(row.ms) / static_cast<float>(max_ms);
                if (fill_w > 0.5f) {
                    // #e8b04a → #e6716b, like the prototype's .bar i.
                    const auto fill = D2D1::RectF(track.left, track.top, track.left + fill_w, track.bottom);
                    const D2D1_GRADIENT_STOP stops_data[2] = {{0.0f, D2D1::ColorF(0xE8B04A)}, {1.0f, D2D1::ColorF(0xE6716B)}};
                    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> stops;
                    dc->CreateGradientStopCollection(stops_data, 2, &stops);
                    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> brush;
                    if (stops)
                        dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(fill.left, 0),
                                                                                          D2D1::Point2F(fill.right, 0)),
                                                      stops.Get(), &brush);
                    if (brush) dc->FillRoundedRectangle(D2D1::RoundedRect(fill, 3 * s, 3 * s), brush.Get());
                    else painter_.FillRoundedRect(fill, 3 * s, amber);
                }
                right -= bar_w + 10 * s;
                const float text_right = (std::max)(text_left + 40 * s, right);
                painter_.DrawText(row.title, D2D1::RectF(text_left, r.top + 4 * s, text_right, mid + 1 * s), title_format,
                                  row.on ? theme.text : theme.text_secondary);
                painter_.DrawText(row.publisher, D2D1::RectF(text_left, mid, text_right, r.bottom - 3 * s),
                                  compositor_->SmallFormat(), theme.text_secondary);
            }

            // 来自其他工具的禁用标记.
            ov_card(g.marks_card, sysctx_text::MarksTitle(), sysctx_text::MarksCaption());
            if (g.marks_empty.bottom > g.marks_empty.top)
                painter_.DrawText(sysctx_text::MarksEmpty(), g.marks_empty, compositor_->SmallFormat(), theme.text_secondary);
            for (size_t i = 0; i < g.mark_rows.size() && i < ov.mark_rows.size() && i < g.mark_restore.size(); ++i) {
                const auto& r = g.mark_rows[i];
                const SysCtxMarkRow& row = ov.mark_rows[i];
                if (i > 0) divider(r.left, r.right, r.top);
                const float mid = (r.top + r.bottom) * 0.5f;
                icon_box(D2D1::RectF(r.left, mid - 14 * s, r.left + 28 * s, mid + 14 * s), row.icon_path, row.glyph, 1.0f);
                const auto& restore = g.mark_restore[i];
                button(restore, sysctx_text::Restore(), {}, kSysCtxMarkRestoreBase + static_cast<int>(i), ready);
                const float text_right = restore.left - 10 * s;
                painter_.DrawText(row.title, D2D1::RectF(r.left + 38 * s, r.top + 5 * s, text_right, mid + 1 * s),
                                  compositor_->TextFormat(), theme.text);
                painter_.DrawText(row.registry, D2D1::RectF(r.left + 38 * s, mid, text_right, r.bottom - 4 * s),
                                  compositor_->SmallFormat(), theme.text_secondary);
            }

            // 最近的改动.
            ov_card(g.recent_card, sysctx_text::RecentTitle(), sysctx_text::RecentCaption());
            if (g.recent_empty.bottom > g.recent_empty.top)
                painter_.DrawText(sysctx_text::RecentEmpty(), g.recent_empty, compositor_->SmallFormat(), theme.text_secondary);
            for (size_t i = 0; i < g.recent_rows.size() && i < ov.recent.size(); ++i) {
                const auto& r = g.recent_rows[i];
                const SysCtxChangeRow& row = ov.recent[i];
                if (i > 0) divider(r.left, r.right, r.top);
                const float mid = (r.top + r.bottom) * 0.5f;
                const std::wstring title = row.undone ? sysctx_text::UndonePrefix() + row.title : row.title;
                painter_.DrawText(title, D2D1::RectF(r.left, r.top + 3 * s, r.right, mid + 1 * s), compositor_->TextFormat(),
                                  row.undone ? theme.text_secondary : theme.text);
                painter_.DrawText(row.caption, D2D1::RectF(r.left, mid, r.right, r.bottom - 3 * s), compositor_->SmallFormat(),
                                  theme.text_secondary);
            }
        }

        if (o.empty.bottom > o.empty.top) {
            const std::wstring text = v->state == SysCtxView::State::Loading && v->total == 0
                                          ? std::wstring(sysctx_text::Loading())
                                          : std::wstring(sysctx_text::Empty(v->filter != kSysCtxFilterAll));
            painter_.DrawText(text, o.empty, compositor_->TextFormat(), theme.text_secondary,
                              glass::HorizontalAlignment::Center);
        }
        const float rh = kSysCtxRowDip * s;
        for (size_t i = 0; i < o.rows.size() && i < v->rows.size(); ++i) {
            const auto r = o.rows[i];
            if (r.bottom < l.content.top || r.top > l.content.bottom) continue;  // off screen
            const SysCtxRowView& row = v->rows[i];
            const float mid = r.top + rh * 0.5f;
            if (row.selected) {
                painter_.FillRoundedRect(r, 8 * s, theme.fill_selected);
                painter_.StrokeRoundedRect(r, 8 * s, theme.stroke_card, 1);
            } else if (hovered(kSysCtxSelectBase + static_cast<int>(i)) || hovered(kSysCtxRowBase + static_cast<int>(i)) ||
                       hovered(kSysCtxMoreBase + static_cast<int>(i)) || hovered(kSysCtxPulseBase + static_cast<int>(i)) || hovered(kSysCtxRemoveBase + static_cast<int>(i))) {
                painter_.FillRoundedRect(r, 8 * s, theme.fill_hover);
            }
            if (row.pending)
                painter_.FillRoundedRect(D2D1::RectF(r.left + 2 * s, r.top + 12 * s, r.left + 5 * s, r.top + rh - 12 * s),
                                         1.5f * s, amber);
            const float dim = row.on ? 1.0f : 0.5f;
            icon_box(D2D1::RectF(r.left + 10 * s, mid - 14 * s, r.left + 38 * s, mid + 14 * s), row.icon_path, row.glyph, dim);

            // Right side: "…", then the switch or why there is none, then badges.
            {
                glass::ControlState state{};
                state.hovered = hovered(kSysCtxMoreBase + static_cast<int>(i));
                painter_.DrawButton({o.more[i], {}, L"\xE712", glass::ButtonKind::Transparent, state, true});
            }
            const float text_left = r.left + (50 + (std::min)(row.depth, uint16_t{3}) * 12) * s;
            const wchar_t* second_line_status = nullptr;
            float badge_right = o.switches[i].left - 10 * s;
            if (row.deletable && i < o.removes.size()) {
                // Leftover: 删除 (red) in the switch's place; 撤回 once queued.
                const D2D1_RECT_F& b = o.removes[i];
                glass::ControlState state{};
                state.enabled = ready;
                state.hovered = ready && hovered(kSysCtxRemoveBase + static_cast<int>(i));
                glass::ButtonSpec spec{b, row.deleting ? sysctx_text::RowKeep() : sysctx_text::RowDelete(),
                                        row.deleting ? L"\xE7A7" : L"\xE74D",
                                        row.deleting ? glass::ButtonKind::Standard : glass::ButtonKind::Danger, state};
                spec.skip_glyph = true;
                painter_.DrawButton(spec);
                const float bm = (b.top + b.bottom) * 0.5f;
                DrawIconText(b.left + 8 * s, bm - 10 * s, 20 * s, 20 * s, row.deleting ? L"\xE7A7" : L"\xE74D", L"",
                             !ready ? theme.text_disabled : row.deleting ? theme.text : D2D1::ColorF(D2D1::ColorF::White),
                             0.62f);
                badge_right = b.left - 10 * s;
            } else if (SysCtxPulseOnlyAction(row) && i < o.pulse_buttons.size()) {
                glass::ControlState state{};
                state.enabled = ready;
                state.hovered = ready && hovered(kSysCtxPulseBase + static_cast<int>(i));
                painter_.DrawButton({o.pulse_buttons[i], SysCtxPulseActionText(row), L"", glass::ButtonKind::Standard, state});
                badge_right = o.pulse_buttons[i].left - 10 * s;
            } else if (SysCtxSwitchable(row)) {
                glass::ControlState state{};
                state.checked = row.on;
                state.enabled = ready;
                state.hovered = ready && hovered(kSysCtxRowBase + static_cast<int>(i));
                painter_.DrawSwitch(o.switches[i], L"", state);
            } else {
                const wchar_t* note = row.locked ? (row.system_owned ? sysctx_text::SystemOwned() : sysctx_text::Protected())
                                                 : sysctx_text::ReadOnly();
                const float w = CellTextWidth(note, true);
                const float note_right = o.switches[i].right;
                if (SystemCtxReadOnlyStatusGeometry(text_left, note_right, w, s, badge_right)) {
                    // The full source and protection explanation remain in Details.
                    second_line_status = note;
                } else {
                    painter_.DrawText(note, D2D1::RectF(note_right - w - 2 * s, r.top, note_right + 2 * s, r.top + rh),
                                      compositor_->SmallFormat(), theme.text_secondary);
                    DrawIconText(note_right - w - 20 * s, mid - 8 * s, 16 * s, 16 * s, row.locked ? L"\xE72E" : L"\xE946", L"",
                                 theme.text_secondary, 0.7f);
                }
            }
            auto badge = [&](std::wstring_view text, glass::BadgeKind kind) {
                const float w = painter_.MeasureBadgeWidth(text);
                if (badge_right - w < text_left + 120 * s) return;  // the title keeps priority
                glass::BadgeSpec spec;
                spec.bounds = D2D1::RectF(badge_right - w, mid - 10 * s, badge_right, mid + 10 * s);
                spec.text = text;
                spec.kind = kind;
                painter_.DrawBadge(spec);
                badge_right -= w + 6 * s;
            };
            if (SysCtxPulseOnlyAction(row)) badge(sysctx_text::ReadOnly(), glass::BadgeKind::Neutral);
            else if (row.machine) badge(sysctx_text::Admin(), glass::BadgeKind::Warning);
            else if (SysCtxSwitchable(row)) badge(sysctx_text::NoAdmin(), glass::BadgeKind::Success);
            // Queued state first: it must not be the badge that runs out of room.
            if (row.deleting) badge(sysctx_text::WillDelete(), glass::BadgeKind::Danger);
            else if (row.pending) badge(sysctx_text::Queued(), glass::BadgeKind::Accent);
            if (row.extended) badge(sysctx_text::Shift(), glass::BadgeKind::Keycap);
            if (row.place != kSysCtxZoneDefault) badge(sysctx_text::Zone(row.place), glass::BadgeKind::Neutral);
            if (row.default_hidden) badge(sysctx_text::DefaultHidden(), glass::BadgeKind::Neutral);
            if (row.pulse == 2) badge(sysctx_text::PulseHidden(), glass::BadgeKind::Neutral);
            if (row.missing && !row.deleting) badge(sysctx_text::Missing(), glass::BadgeKind::Danger);

            const float text_right = (std::max)(text_left + 40 * s, badge_right - 6 * s);
            const D2D1_COLOR_F title_color = row.deleting ? theme.text_secondary : row.missing ? red
                                           : row.on ? theme.text : theme.text_secondary;
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> text_brush;
            dc->CreateSolidColorBrush(title_color, &text_brush);
            DrawTextEndEllipsis(compositor_, compositor_->TextFormat(), text_brush.Get(), row.title,
                                text_left, r.top + 7 * s, text_right - text_left, mid + 2 * s - (r.top + 7 * s));
            if (row.deleting) {
                // Struck through until 应用更改 removes it.
                const float tw = (std::min)(CellTextWidth(row.title, false), text_right - text_left);
                const float ty = r.top + 7 * s + (mid + 2 * s - r.top - 7 * s) * 0.5f;
                painter_.FillRoundedRect(D2D1::RectF(text_left, ty - 0.5f * s, text_left + tw, ty + 0.5f * s), 0,
                                         theme.text_secondary);
            }
            if (text_brush) text_brush->SetColor(theme.text_secondary);
            DrawTextEndEllipsis(compositor_, compositor_->SmallFormat(), text_brush.Get(),
                                second_line_status ? std::wstring(second_line_status) : row.subtitle,
                                text_left, mid + 1 * s, text_right - text_left, r.top + rh - 6 * s - (mid + 1 * s));
            if (!o.wide && static_cast<int>(i) == v->selected) {
                divider(r.left + 46 * s, r.right - 12 * s, r.top + rh);
                draw_detail(row);
            }
        }
    }

    // ---- side panel: live preview / details ------------------------------------------
    if (o.side_card.right > o.side_card.left) {
        card(o.side_card);
        auto tab = [&](const D2D1_RECT_F& r, const wchar_t* text, bool on, int hit) {
            if (on) painter_.FillRoundedRect(r, 6 * s, theme.fill_selected);
            else if (hovered(hit)) painter_.FillRoundedRect(r, 6 * s, theme.fill_hover);
            painter_.DrawText(text, r, compositor_->TextFormat(), on ? theme.text : theme.text_secondary,
                              glass::HorizontalAlignment::Center);
        };
        tab(o.tab_preview, sysctx_text::TabPreview(), v->side_tab == 0, kSysCtxTabPreview);
        tab(o.tab_detail, sysctx_text::TabDetail(), v->side_tab == 1, kSysCtxTabDetail);
        divider(o.side_card.left, o.side_card.right, o.tab_preview.bottom + 8 * s);
        const auto& b = o.side_body;
        if (v->side_tab == 1) {
            if (v->selected >= 0 && v->selected < static_cast<int>(v->rows.size())) draw_detail(v->rows[static_cast<size_t>(v->selected)]);
            else painter_.DrawWrappedCaption(sysctx_text::NoSelection(), D2D1::Point2F(b.left, b.top + 4 * s),
                                             b.right - b.left, theme.text_secondary);
        } else if (v->overview.shown) {
            // 概览: no scene chosen for the preview yet (the prototype's hint + infobox).
            const float w = b.right - b.left;
            painter_.DrawWrappedCaption(sysctx_text::OverviewSideHint(), D2D1::Point2F(b.left, b.top + 4 * s), w,
                                        theme.text_secondary);
            const float note_top = b.top + 4 * s + painter_.MeasureWrappedCaptionHeight(sysctx_text::OverviewSideHint(), w) + 14 * s;
            const float note_h = painter_.MeasureWrappedCaptionHeight(sysctx_text::OverviewSideNote(), w - 48 * s) + 24 * s;
            const auto note = D2D1::RectF(b.left, note_top, b.right, note_top + note_h);
            painter_.FillRoundedRect(note, 8 * s, subtle);
            painter_.StrokeRoundedRect(note, 8 * s, theme.stroke_card, 1);
            DrawIconText(note.left + 12 * s, note.top + 12 * s, 16 * s, 16 * s, L"\xE946", L"", theme.text_secondary, 0.8f);
            painter_.DrawWrappedCaption(sysctx_text::OverviewSideNote(), D2D1::Point2F(note.left + 36 * s, note.top + 12 * s),
                                        w - 48 * s, theme.text_secondary);
        } else {
            const SysCtxPreviewLayout pl = LayoutSysCtxPreview(*v, b, s);
            const bool live = pl.dragging && v->drag_item >= 0 && v->drag_item < static_cast<int>(v->preview.size());
            const SysCtxPreviewItem* held = live ? &v->preview[static_cast<size_t>(v->drag_item)] : nullptr;
            // Head: the scene; while dragging, what the drop can do.
            const std::wstring head = held ? std::wstring(held->movable ? sysctx_text::DragHintVerb() : sysctx_text::DragHintHandler())
                                           : sysctx_text::PreviewHead(*v);
            painter_.DrawText(head, pl.head, compositor_->SmallFormat(), held ? theme.accent : theme.text_secondary);

            auto grip = [&](float x, float cy, const D2D1_COLOR_F& color) {
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
                dc->CreateSolidColorBrush(color, &br);
                if (!br) return;
                for (int col = 0; col < 2; ++col)
                    for (int k = -1; k <= 1; ++k)
                        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + col * 3.5f * s, cy + k * 4.5f * s), 1.1f * s, 1.1f * s), br.Get());
            };
            auto insertion = [&](float x0, float x1, float y0) {
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
                dc->CreateSolidColorBrush(theme.accent, &br);
                if (!br) return;
                dc->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y0), br.Get(), 2 * s);
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> inner;
                dc->CreateSolidColorBrush(theme.surface_flyout, &inner);
                if (inner) dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x0, y0), 3.5f * s, 3.5f * s), inner.Get());
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x0, y0), 3 * s, 3 * s), br.Get(), 1.5f * s);
            };
            // One menu item; `shelf`: drawn dimmed on the 已隐藏 shelf.
            auto draw_item = [&](const SysCtxPreviewItem& p, const D2D1_RECT_F& r, bool shelf) {
                if (p.change == 1) painter_.FillRoundedRect(r, 5 * s, WithAlpha(red, 0.12f));
                else if (p.change == 2) painter_.FillRoundedRect(r, 5 * s, WithAlpha(green, 0.12f));
                else if (p.moved) painter_.FillRoundedRect(r, 5 * s, WithAlpha(theme.accent, 0.12f));
                if (p.selected) painter_.StrokeRoundedRect(r, 5 * s, WithAlpha(theme.accent, 0.7f), 1);
                const float mid = (r.top + r.bottom) * 0.5f;
                const bool dim = shelf && p.change != 1;
                icon_box(D2D1::RectF(r.left + 12 * s, mid - 9 * s, r.left + 30 * s, mid + 9 * s), p.icon_path, p.glyph,
                         dim || p.change == 1 ? 0.5f : 1.0f, false);
                const wchar_t* tag = p.change == 1 ? sysctx_text::WillHide()
                                   : p.change == 2 ? sysctx_text::WillShow()
                                   : p.moved       ? sysctx_text::Moved(p.moved - 1)
                                   : !shelf && p.zone != kSysCtxZoneDefault ? sysctx_text::Zone(p.zone) : L"";
                const D2D1_COLOR_F tag_color = p.change == 1 ? red : p.change == 2 ? green : p.moved ? theme.accent : theme.text_secondary;
                const float tag_w = *tag ? CellTextWidth(tag, true) + 10 * s : 0.0f;
                std::wstring title = p.title;
                if (p.extended) title += L"  \x21E7";
                painter_.DrawText(title, D2D1::RectF(r.left + 38 * s, r.top, r.right - 8 * s - tag_w, r.bottom),
                                  compositor_->TextFormat(), dim || p.change == 1 ? theme.text_secondary : theme.text);
                if (*tag)
                    painter_.DrawText(tag, D2D1::RectF(r.right - 8 * s - tag_w, r.top, r.right - 8 * s, r.bottom),
                                      compositor_->SmallFormat(), tag_color, glass::HorizontalAlignment::Right);
            };

            // Menu surface.
            painter_.FillRoundedRect(D2D1::RectF(pl.menu.left + 1 * s, pl.menu.top + 2 * s, pl.menu.right + 1 * s, pl.menu.bottom + 3 * s),
                                     8 * s, D2D1::ColorF(0, 0, 0, 0.06f));
            painter_.FillRoundedRect(pl.menu, 8 * s, theme.surface_flyout);
            painter_.StrokeRoundedRect(pl.menu, 8 * s, theme.stroke_card, 1);
            for (int z = 0; z < 3; ++z) {
                const auto& r = pl.zone_label[static_cast<size_t>(z)];
                if (r.bottom <= r.top) continue;
                const bool target = pl.drop_zone == z;
                const wchar_t* label = sysctx_text::Zone(z);
                const float w = CellTextWidth(label, true);
                painter_.DrawText(label, D2D1::RectF(r.left + 8 * s, r.top, r.left + 12 * s + w, r.bottom), compositor_->SmallFormat(),
                                  target ? theme.accent : theme.text_secondary);
                const float ly = (r.top + r.bottom) * 0.5f;
                painter_.FillRoundedRect(D2D1::RectF(r.left + 18 * s + w, ly, r.right - 8 * s, ly + 1),
                                         0, target ? WithAlpha(theme.accent, 0.6f) : theme.stroke_divider);
            }
            // 已隐藏 shelf.
            const int shelf_count = static_cast<int>(std::count_if(v->preview.begin(), v->preview.end(),
                                                                   [](const SysCtxPreviewItem& p) { return p.hidden; }));
            const bool shelf_target = pl.drop_zone == kSysCtxZoneHidden;
            painter_.DrawText(sysctx_text::ShelfHead(shelf_count), pl.shelf_head, compositor_->SmallFormat(),
                              shelf_target ? theme.accent : theme.text_secondary);
            painter_.FillRoundedRect(pl.shelf, 8 * s, shelf_target ? WithAlpha(theme.accent, 0.10f) : subtle);
            painter_.StrokeRoundedRect(pl.shelf, 8 * s, shelf_target ? WithAlpha(theme.accent, 0.6f) : theme.stroke_card, 1);
            if (shelf_count == 0 && !(shelf_target && pl.gap.bottom > pl.gap.top))
                painter_.DrawText(sysctx_text::ShelfEmpty(), pl.shelf, compositor_->SmallFormat(), theme.text_secondary,
                                  glass::HorizontalAlignment::Center);

            for (size_t i = 0; i < pl.items.size() && i < v->preview.size(); ++i) {
                const auto& r = pl.items[i];
                if (r.bottom <= r.top) continue;
                const auto& p = v->preview[i];
                const bool hover = !pl.dragging && hovered(kSysCtxPreviewBase + static_cast<int>(i));
                if (hover) painter_.FillRoundedRect(r, 5 * s, theme.fill_hover);
                draw_item(p, r, p.hidden);
                if (hover && p.draggable) grip(r.left + 3 * s, (r.top + r.bottom) * 0.5f, theme.text_secondary);
            }
            if (pl.more_menu_count > 0)
                painter_.DrawText(sysctx_text::More(pl.more_menu_count),
                                  D2D1::RectF(pl.more_menu.left + 38 * s, pl.more_menu.top, pl.more_menu.right, pl.more_menu.bottom),
                                  compositor_->SmallFormat(), theme.text_secondary);
            if (pl.more_shelf_count > 0)
                painter_.DrawText(sysctx_text::More(pl.more_shelf_count),
                                  D2D1::RectF(pl.more_shelf.left + 38 * s, pl.more_shelf.top, pl.more_shelf.right, pl.more_shelf.bottom),
                                  compositor_->SmallFormat(), theme.text_secondary);
            if (held) {
                // The landing place, then the item riding on the pointer.
                insertion(pl.gap.left + 2 * s, pl.gap.right - 2 * s, (pl.gap.top + pl.gap.bottom) * 0.5f);
                const auto& g = pl.ghost;
                painter_.FillRoundedRect(D2D1::RectF(g.left - 1 * s, g.top + 3 * s, g.right + 1 * s, g.bottom + 6 * s), 7 * s,
                                         D2D1::ColorF(0.16f, 0.2f, 0.35f, 0.08f));
                painter_.FillRoundedRect(D2D1::RectF(g.left, g.top + 1 * s, g.right, g.bottom + 3 * s), 6 * s,
                                         D2D1::ColorF(0.16f, 0.2f, 0.35f, 0.08f));
                painter_.FillRoundedRect(g, 6 * s, theme.surface_flyout);
                painter_.StrokeRoundedRect(g, 6 * s, theme.stroke_card, 1);
                draw_item(*held, g, false);
                grip(g.left + 3 * s, (g.top + g.bottom) * 0.5f, theme.text_secondary);
            }

            // Legend.
            const float ly = pl.legend.top + 2 * s;
            float lx = b.left;
            auto legend = [&](const D2D1_COLOR_F& c, const wchar_t* text) {
                painter_.FillRoundedRect(D2D1::RectF(lx, ly + 5 * s, lx + 8 * s, ly + 13 * s), 2 * s, c);
                const float w = CellTextWidth(text, true);
                painter_.DrawText(text, D2D1::RectF(lx + 13 * s, ly, lx + 15 * s + w, ly + 18 * s), compositor_->SmallFormat(),
                                  theme.text_secondary);
                lx += w + 28 * s;
            };
            legend(WithAlpha(red, 0.7f), sysctx_text::WillHide());
            legend(WithAlpha(green, 0.7f), sysctx_text::WillShow());
            legend(WithAlpha(theme.accent, 0.7f), sysctx_text::WillMove());
            painter_.DrawText(sysctx_text::PreviewNote(), D2D1::RectF(b.left, ly + 20 * s, b.right, ly + 38 * s),
                              compositor_->SmallFormat(), theme.text_secondary);
        }
    }

    // ---- floating pending bar ------------------------------------------------------------
    if (o.pending_bar.right > o.pending_bar.left) {
        const auto& r = o.pending_bar;
        painter_.FillRoundedRect(D2D1::RectF(r.left - 2 * s, r.top + 2 * s, r.right + 2 * s, r.bottom + 6 * s), 14 * s,
                                 D2D1::ColorF(0, 0.18f));
        auto surface = theme;
        const bool optical = DrawInFrameFlyout(r, 12 * s, surface);
        if (!optical) painter_.FillRoundedRect(r, 12 * s, surface.surface_flyout);
        else painter_.BeginFrame(surface);
        painter_.StrokeRoundedRect(r, 12 * s, surface.stroke_card, 1);
        const float mid = (r.top + r.bottom) * 0.5f;
        const auto box = D2D1::RectF(r.left + 14 * s, mid - 15 * s, r.left + 44 * s, mid + 15 * s);
        painter_.FillRoundedRect(box, 8 * s, WithAlpha(amber, 0.16f));
        const bool applying = v->state == SysCtxView::State::Applying;
        DrawIconText(box.left + 7 * s, box.top + 7 * s, 16 * s, 16 * s, applying ? L"\xE895" : L"\xEA18", L"", amber, 0.8f);
        const float text_right = o.discard.right > o.discard.left ? o.discard.left - 12 * s : r.right - 14 * s;
        if (applying) {
            painter_.DrawText(sysctx_text::Applying(), D2D1::RectF(box.right + 12 * s, r.top, text_right, r.bottom),
                              compositor_->TextFormat(), surface.text);
        } else {
            painter_.DrawText(sysctx_text::PendingTitle(v->pending), D2D1::RectF(box.right + 12 * s, mid - 19 * s, text_right, mid + 1 * s),
                              title_format, surface.text);
            painter_.DrawText(sysctx_text::PendingCaption(*v), D2D1::RectF(box.right + 12 * s, mid + 1 * s, text_right, mid + 19 * s),
                              compositor_->SmallFormat(), surface.text_secondary);
        }
        button(o.discard, sysctx_text::Discard(), {}, kSysCtxDiscard, ready);
        button(o.apply, sysctx_text::Apply(), L"\xEA18", kSysCtxApply, ready, glass::ButtonKind::Primary);
        if (optical) painter_.BeginFrame(theme);
    }
}

// Top of preview item `item` at rest (grab offset when a press arms a drag).
float MainRenderer::SysCtxPreviewItemTop(const WindowViewModel& vm, const D2D1_RECT_F& rect, int item) {
    const SysCtxView* v = vm.settings_sysctx.get();
    if (!v || vm.settings_page != 6 || v->side_tab != 0) return NAN;
    const auto l = MakeSettingsLayout(vm, rect, scale_, title_bar_height_, status_height_, &painter_);
    if (l.sysctx.side_body.bottom <= l.sysctx.side_body.top) return NAN;
    const auto pl = LayoutSysCtxPreview(*v, l.sysctx.side_body, scale_, false);
    if (item < 0 || item >= static_cast<int>(pl.items.size())) return NAN;
    const auto& r = pl.items[static_cast<size_t>(item)];
    return r.bottom > r.top ? r.top : NAN;
}

// Where the live drag would land if released at (x, y); kSysCtxZoneNone when
// the pointer left the side panel (the drop is cancelled, as on the Pulse menu page).
int MainRenderer::SysCtxDropZone(const WindowViewModel& vm, const D2D1_RECT_F& rect, float x, float y) {
    const SysCtxView* v = vm.settings_sysctx.get();
    if (!v || vm.settings_page != 6) return kSysCtxZoneNone;
    const auto l = MakeSettingsLayout(vm, rect, scale_, title_bar_height_, status_height_, &painter_);
    const auto& card = l.sysctx.side_card;
    const float slack = 40 * scale_;
    if (card.bottom <= card.top || x < card.left - slack || x > card.right + slack || y < card.top - slack ||
        y > card.bottom + slack)
        return kSysCtxZoneNone;
    return LayoutSysCtxPreview(*v, l.sysctx.side_body, scale_).drop_zone;
}

} // namespace pulse::ui
