// theme_panel.cpp - The theme flyout (concept v6 #themeFly): LayoutPanel's
// third mode, opened from the title bar's 主题 button. Tabs 主题包 (one card
// per theme with a miniature window and its swatches), 微调 (深浅, 材质,
// 对比度, 选中样式, 标签页, 字号, 图标) and 组合 (where colors, file
// icons and the layout each come from), then 安装 .pulse-ext… and 编辑布局.
#include "layout_panel.h"
#include "window_helpers.h"

#include "../common/localization.h"

#include <algorithm>
#include <cmath>

namespace pulse::ui {
namespace {

using Sid = pulse::l10n::StringId;

constexpr float kThemeWidthDip = 452.0f;
constexpr float kPadDip = 16.0f;
constexpr float kTopPadDip = 14.0f;        // #themeFly padding-top
constexpr float kTabDip = 26.0f;           // .fseg buttons
constexpr float kSegPadDip = 16.0f;        // .fseg button padding 0 8px
constexpr float kHeadGapDip = 10.0f;       // .tf-head margin-bottom
constexpr float kCardGapDip = 8.0f;
constexpr float kPreviewDip = 80.0f;       // #themeFly .pk .pv: a miniature window
constexpr float kCardDip = 6.0f + kPreviewDip + 7.0f + 18.0f + 15.0f + 3.0f + 15.0f + 8.0f;
constexpr float kAccentHeadDip = 22.0f;    // 组合's h6 (padding-top 0): 16 + 6
constexpr float kRowDip = 32.0f;           // .segrow, as tight as the 界面 flyout's rows
constexpr float kSegDip = 26.0f;
constexpr float kSliderDip = 84.0f;        // .tune input[type=range]
constexpr float kSliderGapDip = 8.0f;
constexpr float kMixLabelDip = 62.0f;      // .mixrow>span:first-child
constexpr float kMixRowDip = 34.0f;        // .mixrow
constexpr float kMixChipDip = 24.0f;       // .src button
constexpr float kMixChipGapDip = 3.0f;
constexpr float kFootGapDip = 12.0f;
constexpr float kFootDip = 52.0f;

constexpr int kTabCount = 3;
constexpr Sid kTabs[kTabCount] = {Sid::ThemeFlyTabPacks, Sid::ThemeFlyTabTune, Sid::ThemeFlyTabMix};
constexpr Sid kTuneLabels[kThemeTuneRows] = {Sid::ThemeFlyMode, Sid::ThemeFlyMaterial, Sid::ThemeFlyContrast,
                                             Sid::ThemeFlySelection, Sid::ThemeFlyTabs, Sid::ThemeFlyFont,
                                             Sid::ThemeFlyIcons};
constexpr Sid kTuneText[kThemeTuneRows][3] = {
    {Sid::ThemeFlyLight, Sid::ThemeFlyDark, Sid::ThemeFlySystem},
    {Sid::ThemeFlySolid, Sid::ThemeFlyMica, Sid::ThemeFlyAcrylic},
    {Sid::ThemeFlyContrastSoft, Sid::LayoutSegStandard, Sid::ThemeFlyContrastHigh},
    {Sid::ThemeFlySelectionBar, Sid::ThemeFlySelectionFill, Sid::ThemeFlySelectionOutline},
    {Sid::ThemeFlyTabsCard, Sid::ThemeFlyTabsLine, Sid::ThemeFlyTabsPill},
    {Sid::ThemeFlyFontSmall, Sid::LayoutSegStandard, Sid::ThemeFlyFontLarge},
    {Sid::ThemeFlyIconsTwoTone, Sid::ThemeFlyIconsMono, Sid::ThemeFlyIconsMono}};
constexpr Sid kMixLabels[kThemeMixRows] = {Sid::ThemeFlyMixColors, Sid::ThemeFlyMixCommandIcons, Sid::ThemeFlyMixIcons,
                                           Sid::ThemeFlyMixLayout};

constexpr int TuneOptions(int row) { return row == kTuneIcons ? 2 : 3; }

bool InsideRect(const D2D1_RECT_F& rc, float x, float y) {
    return x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom;
}

bool HighContrastOn() {
    HIGHCONTRASTW hc{sizeof(hc)};
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
}

D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) {
    c.a = a;
    return c;
}

int CardRows(size_t cards) { return static_cast<int>((cards + 2) / 3); }

}  // namespace

float LayoutPanel::MixChipWidth(const ThemeMixChip& chip) const {
    return std::ceil(Measure(chip.name, seg_bold_.get())) + (kSegPadDip + (chip.has_dot ? 13.0f : 0.0f)) * scale_;
}

// Lines the 组合 row's chips wrap onto between the label column and the edge.
int LayoutPanel::MixLines(int row) const {
    const float s = scale_;
    const float avail = (kThemeWidthDip - 2.0f * kPadDip - kMixLabelDip - 8.0f) * s;
    int lines = 1;
    float x = 0.0f;
    for (const auto& chip : theme_state_.mix[static_cast<size_t>(row)]) {
        const float w = MixChipWidth(chip);
        if (x > 0.0f && x + w > avail) { ++lines; x = 0.0f; }
        x += w + kMixChipGapDip * s;
    }
    return lines;
}

float LayoutPanel::ThemeHeightDip() const {
    float h = kTopPadDip + kTabDip + kHeadGapDip;
    if (theme_state_.tab == 0) {
        const int rows = (std::max)(1, CardRows(theme_state_.cards.size()));
        h += static_cast<float>(rows) * kCardDip + static_cast<float>(rows - 1) * kCardGapDip;
    } else if (theme_state_.tab == 1) {
        h += static_cast<float>(kThemeTuneRows) * kRowDip;
    } else {
        h += kAccentHeadDip;
        for (int r = 0; r < kThemeMixRows; ++r)
            h += kMixRowDip + static_cast<float>(MixLines(r) - 1) * (kMixChipDip + kMixChipGapDip);
    }
    return h + kFootGapDip + kFootDip;
}

void LayoutPanel::LayoutTheme() {
    const float s = scale_;
    const float m = Margin();
    const float left = m + kPadDip * s, right = m + (kThemeWidthDip - kPadDip) * s;
    float y = m + kTopPadDip * s;
    const bool glass = painter_.GlassWorkspace();
    float x = left;
    for (int i = 0; i < kTabCount; ++i) {
        const float w = glass ? 74*s : std::ceil(Measure(l10n::Get(kTabs[i]), seg_bold_.get())) + kSegPadDip * s;
        theme_tab_rc_[static_cast<size_t>(i)] = D2D1::RectF(x, y, x + w, y + (glass ? 30 : kTabDip) * s);
        x += w;
    }
    y += (kTabDip + kHeadGapDip) * s;
    theme_card_rc_.clear();
    tune_rc_ = {};
    stroke_rc_ = stroke_label_rc_ = {};
    for (auto& rcs : mix_rc_) rcs.clear();
    if (theme_state_.tab == 0) {
        const float card_w = glass && theme_state_.cards.size() == 1 ? right - left :
            (right - left - 2.0f * kCardGapDip * s) / 3.0f;
        for (size_t i = 0; i < theme_state_.cards.size(); ++i) {
            const float cx = left + static_cast<float>(i % 3) * (card_w + kCardGapDip * s);
            const float cy = y + static_cast<float>(i / 3) * (kCardDip + kCardGapDip) * s;
            theme_card_rc_.push_back(D2D1::RectF(cx, cy, cx + card_w, cy + kCardDip * s));
        }
        const int rows = (std::max)(1, CardRows(theme_state_.cards.size()));
        y += (static_cast<float>(rows) * kCardDip + static_cast<float>(rows - 1) * kCardGapDip) * s;
    } else if (theme_state_.tab == 1) {
        const float start = y;
        for (int r = 0; r < kThemeTuneRows; ++r) {
            if (glass) {
                const bool span = r == kTuneIcons;
                const float width = span ? right - left : (right - left - 10*s) * 0.5f;
                const float tile_x = left + (span || r % 2 == 0 ? 0 : width + 10*s);
                const float t = start + (span ? 190.0f : 25.0f + (r / 2) * 60.0f) * s;
                tune_y_[static_cast<size_t>(r)] = t;
                y = start + kThemeTuneRows * kRowDip * s;
                if (r == kTuneMode && !theme_state_.mode_note.empty()) continue;
                if (span) {
                    stroke_rc_ = D2D1::RectF(right - 128*s, t, right - 12*s, t + kSegDip*s);
                    stroke_label_rc_ = D2D1::RectF(right - 202*s, t, right - 140*s, t + kSegDip*s);
                }
                const float x1 = span ? left + 84*s : tile_x + 6*s;
                const float end = span ? left + 212*s : tile_x + width - 6*s;
                const float cell = (end - x1) / static_cast<float>(TuneOptions(r));
                for (int k = 0; k < TuneOptions(r); ++k) {
                    tune_rc_[r][k] = D2D1::RectF(x1+k*cell, t, x1+(k+1)*cell, t+kSegDip*s);
                }
                continue;
            }
            const float top = y + (kRowDip - kSegDip) * 0.5f * s;
            tune_y_[static_cast<size_t>(r)] = top;
            if (r == 0 && !theme_state_.mode_note.empty()) { y += kRowDip * s; continue; }
            const int options = TuneOptions(r);
            float widths[3]{}, total = 0.0f;
            for (int k = 0; k < options; ++k) {
                widths[k] = std::ceil(Measure(l10n::Get(kTuneText[r][k]), seg_bold_.get())) + kSegPadDip * s;
                total += widths[k];
            }
            float seg_right = right;
            if (r == kTuneIcons) {  // .rg: the segments, 线宽, then the line width slider
                stroke_rc_ = D2D1::RectF(right - kSliderDip * s, top, right, top + kSegDip * s);
                const float caption = std::ceil(Measure(l10n::Get(Sid::ThemeFlyStroke), seg_.get()));
                stroke_label_rc_ = D2D1::RectF(stroke_rc_.left - 6.0f * s - caption, top, stroke_rc_.left - 6.0f * s,
                                               top + kSegDip * s);
                seg_right = stroke_label_rc_.left - kSliderGapDip * s;
            }
            float tx = seg_right - total;
            for (int k = 0; k < options; ++k) {
                tune_rc_[static_cast<size_t>(r)][static_cast<size_t>(k)] = D2D1::RectF(tx, top, tx + widths[k], top + kSegDip * s);
                tx += widths[k];
            }
            y += kRowDip * s;
        }
    } else {
        // 当前组合: a label column, then each source as a chip (wrapping).
        mix_head_y_ = y;
        y += kAccentHeadDip * s;
        const float chips_left = left + (kMixLabelDip + 8.0f) * s;
        const float tile_w = (right-left-10*s)*0.5f;
        const bool grid = glass && std::all_of(theme_state_.mix.begin(), theme_state_.mix.end(), [&](const auto& chips) {
            float used = 0.0f;
            for (const auto& chip : chips) used += MixChipWidth(chip) + kMixChipGapDip*s;
            return used <= tile_w - 14*s;
        });
        for (int r = 0; r < kThemeMixRows; ++r) {
            const auto& chips = theme_state_.mix[static_cast<size_t>(r)];
            const float row_h = (kMixRowDip + static_cast<float>(MixLines(r) - 1) * (kMixChipDip + kMixChipGapDip)) * s;
            mix_y_[static_cast<size_t>(r)] = y;
            float cx = chips_left, cy = y + (kMixRowDip - kMixChipDip) * 0.5f * s;
            if (grid) {
                cx = left + 8*s + (r % 2) * (tile_w + 10*s);
                mix_y_[r] = mix_head_y_ + (kAccentHeadDip + (r/2)*68)*s;
                cy = mix_y_[r] + 30*s;
            }
            for (const auto& chip : chips) {
                const float w = MixChipWidth(chip);
                if (cx > chips_left && cx + w > right) { cx = chips_left; cy += (kMixChipDip + kMixChipGapDip) * s; }
                mix_rc_[static_cast<size_t>(r)].push_back(D2D1::RectF(cx, cy, cx + w, cy + kMixChipDip * s));
                cx += w + kMixChipGapDip * s;
            }
            y += row_h;
        }
    }
    y += kFootGapDip * s;
    footer_y_ = y;
    const float by = y + (kFootDip - 30.0f) * 0.5f * s;
    const float install_w = std::ceil(Measure(l10n::Get(Sid::ThemeFlyInstall), lead_.get())) + 46.0f * s;
    install_rc_ = D2D1::RectF(left, by, left + install_w, by + 30.0f * s);
    const float edit_w = std::ceil(Measure(l10n::Get(Sid::ThemeFlyMoreSettings), lead_.get())) + 46.0f * s;
    edit_rc_ = D2D1::RectF(right - edit_w, by, right, by + 30.0f * s);
    more_rc_ = restore_rc_ = save_rc_ = D2D1::RectF();
    chip_rc_.clear();
    preset_rc_ = {};
    for (auto& rcs : segment_rc_) rcs = {};
}

void LayoutPanel::RenderTheme(ID2D1DeviceContext* dc, const Theme& theme,
                              const std::function<void(std::wstring_view, const D2D1_RECT_F&, IDWriteTextFormat*,
                                                       const D2D1_COLOR_F&, DWRITE_TEXT_ALIGNMENT)>& text_at) {
    const bool hc = HighContrastOn();
    const bool glass = painter_.GlassWorkspace();
    const float s = scale_;
    const D2D1_RECT_F card_rc = CardRect();
    const float left = card_rc.left + kPadDip * s, right = card_rc.right - kPadDip * s;
    const float line_w = (std::max)(1.0f, std::floor(s));
    const auto lead = DWRITE_TEXT_ALIGNMENT_LEADING;
    const bool ink_dark = frame_optical_ ? frame_ink_dark_ : dark_;
    const D2D1_COLOR_F stroke = hc ? theme.text : theme.stroke_card;
    const D2D1_COLOR_F sel = hc ? theme.fill_selected : Alpha(theme.accent, ink_dark ? .20f : .11f);
    const auto fill = [&](const D2D1_RECT_F& r, D2D1_COLOR_F col, float radius) {
        brush_->SetColor(col);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush_.get());
    };
    const auto ring = [&](const D2D1_RECT_F& r, D2D1_COLOR_F col, float radius, float width) {
        brush_->SetColor(col);
        const float k = width / 2;
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + k, r.top + k, r.right - k, r.bottom - k),
                                                   radius - k, radius - k), brush_.get(), width);
    };

    // .tf-head: tabs, and the format note at the right (11px, tertiary).
    {
        const auto& tabs = theme_tab_rc_;
        const auto bar = D2D1::RectF(tabs[0].left, tabs[0].top, tabs.back().right, tabs[0].bottom);
        // 玻璃里整条标签页就是库的 lg::Segmented：液滴、字、字色、悬停和流动动画全归库。
        std::wstring joined;
        for (int i = 0; i < kTabCount; ++i) joined += (i ? L"\n" : L"") + l10n::Get(kTabs[i]);
        const bool whole = glass && painter_.Glass().Widget(GlassWidget::Segmented, bar, {}, {},
                                                            static_cast<float>(theme_state_.tab), 3, joined);
        if (!whole) painter_.DrawSegmentedTrack(bar);
        for (int i = 0; i < kTabCount && !whole; ++i) {
            fluent::SegmentedItemSpec item{};
            item.bounds = tabs[static_cast<size_t>(i)];
            const std::wstring text = l10n::Get(kTabs[i]);
            item.text = text;
            item.shared_track = true;
            item.text_format = seg_.get();
            item.selected_format = seg_bold_.get();
            item.neutral_selected = true;
            item.position = i == 0 ? fluent::SegmentPosition::First
                          : i == kTabCount - 1 ? fluent::SegmentPosition::Last : fluent::SegmentPosition::Middle;
            item.state.selected = item.state.checked = theme_state_.tab == i;
            item.state.hovered = hover_.kind == HitKind::ThemeTab && hover_.index == i;
            item.state.pressed = item.state.hovered && pressed_ == hover_;
            if (whole) {
                if (item.state.hovered && !item.state.selected)
                    painter_.Glass().Draw(GlassPart::Hover, item.bounds, item.state.pressed);
                text_at(text, item.bounds, item.state.selected ? seg_bold_.get() : seg_.get(),
                        item.state.selected ? theme.text : theme.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
            } else painter_.DrawTrackSegment(item);
        }
        text_at(l10n::Get(Sid::ThemeFlyHint), D2D1::RectF(tabs[kTabCount - 1].right + 8.0f * s, tabs[0].top, right, tabs[0].bottom),
                kbd_.get(), theme.text_disabled, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }

    if (theme_state_.tab == 0) {
        // .pk cards: a miniature window in the theme's own colors (two tabs, a sidebar
        // of places, a list with its folder and file icons and its selection), the name
        // with its accent dot, what the theme is (深色 · 亚克力), then the layout it brings.
        const auto fit = [&](const std::wstring& text, float width, IDWriteTextFormat* format) {
            return FitTextEnd(text, width, [&](std::wstring_view t) { return Measure(t, format); });
        };
        const auto bar = [&](float x0, float y, float x1, float h, D2D1_COLOR_F col) {
            if (x1 > x0) fill(D2D1::RectF(x0, y, x1, y + h * s), col, h * 0.5f * s);
        };
        for (size_t i = 0; i < theme_state_.cards.size() && i < theme_card_rc_.size(); ++i) {
            const ThemePanelCard& c = theme_state_.cards[i];
            const D2D1_RECT_F rc = theme_card_rc_[i];
            const bool hot = hover_.kind == HitKind::ThemeCard && hover_.index == static_cast<int>(i);
            const bool featured = glass && theme_state_.cards.size() == 1;
            const float radius = (glass ? 21.0f : 12.0f) * s;
            if (glass) {
                // 库的卡片：一块薄玻璃板；选中只由库的 ✓ 标出（不再铺一层强调色、描一圈蓝边），
                // 悬停是 lg::Menu 的高亮（正文色 10% / 8.5%）。
                painter_.Glass().Widget(GlassWidget::Sheet, rc, {});
                if (hot) fill(rc, ink_dark ? D2D1::ColorF(1, 1, 1, .10f) : D2D1::ColorF(0, 0, 0, .085f), radius);
            } else {
                if (hot || c.selected) fill(rc, c.selected ? sel : theme.fill_hover, radius);
                ring(rc, c.selected ? theme.accent : stroke, radius, c.selected ? 2.0f*s : line_w);
            }

            const auto pv = featured
                ? D2D1::RectF(rc.left+17*s,rc.top+33*s,rc.left+190*s,rc.top+(33+kPreviewDip)*s)
                : D2D1::RectF(rc.left+6*s,rc.top+6*s,rc.right-6*s,rc.top+(6+kPreviewDip)*s);
            const float pr = 8.0f * s;
            const float pw = pv.right - pv.left;
            fill(pv, c.sheet, pr);
            // Title strip: the active tab (a folder and its name) rising out of it, an inactive tab, window dots.
            const float strip = pv.top + 15.0f * s;
            dc->PushAxisAlignedClip(D2D1::RectF(pv.left, pv.top, pv.right, strip), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            fill(pv, c.title, pr);
            fill(D2D1::RectF(pv.left + 7.0f * s, pv.top + 4.0f * s, pv.left + 7.0f * s + pw * 0.27f, strip + 4.0f * s), c.tab,
                 3.0f * s);
            dc->PopAxisAlignedClip();
            fill(D2D1::RectF(pv.left + 12.0f * s, pv.top + 7.5f * s, pv.left + 16.5f * s, pv.top + 11.5f * s), c.folder, 1.0f * s);
            bar(pv.left + 19.5f * s, pv.top + 8.5f * s, pv.left + 3.0f * s + pw * 0.27f, 2.5f, Alpha(c.text, .62f));
            bar(pv.left + 13.0f * s + pw * 0.27f, pv.top + 8.5f * s, pv.left + 7.0f * s + pw * 0.44f, 2.5f, Alpha(c.secondary, .42f));
            brush_->SetColor(Alpha(c.secondary, .45f));
            for (int k = 0; k < 3; ++k)
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pv.right - (9.0f + 7.0f * static_cast<float>(k)) * s, pv.top + 9.5f * s),
                                              1.4f * s, 1.4f * s), brush_.get());
            // Sidebar: four places, the second one current.
            const float side_r = pv.left + pw * 0.31f;
            for (int k = 0; k < 4; ++k) {
                const float ly = strip + (7.0f + 9.0f * static_cast<float>(k)) * s;
                if (k == 1) fill(D2D1::RectF(pv.left + 4.0f * s, ly - 2.75f * s, side_r - 3.0f * s, ly + 6.25f * s),
                                 Alpha(c.accent, .16f), 2.0f * s);
                fill(D2D1::RectF(pv.left + 8.0f * s, ly - 0.25f * s, pv.left + 12.0f * s, ly + 3.75f * s),
                     k == 1 ? c.accent : Alpha(c.folder, .85f), 1.0f * s);
                bar(pv.left + 15.0f * s, ly + 0.25f * s, side_r - (7.0f + 4.0f * static_cast<float>(k % 3)) * s, 3.0f,
                    Alpha(c.text, k == 1 ? .72f : .38f));
            }
            // The list: a header over a divider, two folders and three files, the second row selected.
            const D2D1_RECT_F pane = D2D1::RectF(side_r, strip + 3.0f * s, pv.right - 4.0f * s, pv.bottom - 4.0f * s);
            fill(pane, c.card, 4.0f * s);
            const float lw = pane.right - pane.left;
            bar(pane.left + 8.0f * s, pane.top + 5.0f * s, pane.left + 8.0f * s + lw * 0.16f, 2.5f, Alpha(c.secondary, .5f));
            bar(pane.right - 18.0f * s, pane.top + 5.0f * s, pane.right - 7.0f * s, 2.5f, Alpha(c.secondary, .5f));
            brush_->SetColor(c.divider);
            dc->FillRectangle(D2D1::RectF(pane.left + 4.0f * s, pane.top + 10.5f * s, pane.right - 4.0f * s,
                                          pane.top + 10.5f * s + line_w), brush_.get());
            static constexpr float kNames[5] = {0.44f, 0.56f, 0.36f, 0.50f, 0.30f};
            for (int k = 0; k < 5; ++k) {
                const float ly = pane.top + (15.5f + 8.5f * static_cast<float>(k)) * s;
                if (ly + 4.0f * s > pane.bottom - 2.0f * s) break;
                const bool selected_row = k == 1;
                if (selected_row) {
                    fill(D2D1::RectF(pane.left + 3.0f * s, ly - 2.5f * s, pane.right - 3.0f * s, ly + 5.5f * s), c.selection, 2.0f * s);
                    fill(D2D1::RectF(pane.left + 3.0f * s, ly - 1.5f * s, pane.left + 4.5f * s, ly + 4.5f * s), c.accent, 0.75f * s);
                }
                if (k < 2) fill(D2D1::RectF(pane.left + 8.0f * s, ly - 0.25f * s, pane.left + 13.0f * s, ly + 3.75f * s), c.folder, 1.0f * s);
                else fill(D2D1::RectF(pane.left + 8.75f * s, ly - 0.75f * s, pane.left + 12.25f * s, ly + 4.25f * s), c.file, 0.75f * s);
                bar(pane.left + 16.0f * s, ly + 0.25f * s, pane.left + 16.0f * s + lw * kNames[k], 3.0f,
                    Alpha(c.text, selected_row ? .78f : .48f));
                bar(pane.right - 18.0f * s, ly + 0.25f * s, pane.right - 7.0f * s, 3.0f, Alpha(c.secondary, selected_row ? .55f : .35f));
            }
            ring(pv, ink_dark ? D2D1::ColorF(1, 1, 1, .08f) : D2D1::ColorF(0, 0, 0, .08f), pr, line_w);
            if (featured) {
                const float x = pv.right + 21*s;
                const float end = rc.right - 14*s;
                text_at(fit(c.name,end-x-30*s,body_bold_.get()), D2D1::RectF(x,rc.top+24*s,end-30*s,rc.top+48*s),
                        body_bold_.get(),theme.text,lead);
                if (c.selected) painter_.Glass().Widget(GlassWidget::Check,
                    D2D1::RectF(end-21*s,rc.top+26*s,end-s,rc.top+46*s), {.checked = true}, theme.accent);
                text_at(fit(c.by,end-x,seg_.get()),D2D1::RectF(x,rc.top+49*s,end,rc.top+67*s),seg_.get(),theme.text_secondary,lead);
                text_at(fit(c.note,end-x,kbd_.get()),D2D1::RectF(x,rc.top+67*s,end,rc.top+86*s),kbd_.get(),theme.text_secondary,lead);
                float sx = x;
                for (auto color : {c.accent, c.folder, c.title, c.sheet, c.text}) {
                    painter_.Glass().Widget(GlassWidget::Tag, D2D1::RectF(sx,rc.top+94*s,sx+22*s,rc.top+116*s), {}, color);
                    sx += 29*s;
                }
                continue;
            }

            if (glass && c.selected)
                painter_.Glass().Widget(GlassWidget::Check,
                    D2D1::RectF(pv.right-24*s,pv.top+4*s,pv.right-4*s,pv.top+24*s), {.checked = true}, theme.accent);
            // Name, what the theme is, the layout it brings; text that does not fit ends in "…".
            float ty = pv.bottom + 7.0f * s;
            brush_->SetColor(c.accent);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rc.left + 11.0f * s, ty + 9.0f * s), 4.0f * s, 4.0f * s), brush_.get());
            text_at(fit(c.name, rc.right - rc.left - 26.0f * s, lead_bold_.get()),
                    D2D1::RectF(rc.left + 19.0f * s, ty, rc.right - 7.0f * s, ty + 18.0f * s), lead_bold_.get(), theme.text, lead);
            ty += 18.0f * s;
            text_at(fit(c.by, rc.right - rc.left - 16.0f * s, kbd_.get()),
                    D2D1::RectF(rc.left + 9.0f * s, ty, rc.right - 7.0f * s, ty + 15.0f * s), kbd_.get(), theme.text_secondary, lead);
            ty += 15.0f * s + 3.0f * s;
            if (!c.note.empty()) {
                painter_.DrawGlyph(L"\xF5C5", D2D1::RectF(rc.left + 8.0f * s, ty + 1.0f * s, rc.left + 20.0f * s, ty + 13.0f * s),
                                   theme.text_disabled);
                text_at(fit(c.note, rc.right - 7.0f * s - (rc.left + 24.0f * s), kbd_.get()),
                        D2D1::RectF(rc.left + 24.0f * s, ty - 0.5f * s, rc.right - 7.0f * s, ty + 14.5f * s), kbd_.get(),
                        theme.text_disabled, lead);
            }
        }
    } else if (theme_state_.tab == 1) {
        // 深浅 / 材质 / 对比度 / 选中样式 / 标签页 / 字号 / 图标.
        for (int r = 0; r < kThemeTuneRows; ++r) {
            const float top = tune_y_[static_cast<size_t>(r)];
            const bool span = r == kTuneIcons;
            const float tile_w = span ? right - left : (right - left - 10*s) * 0.5f;
            const float tile_x = left + (span || r % 2 == 0 ? 0 : tile_w + 10*s);
            if (glass) {
                const auto tile = D2D1::RectF(tile_x, top-(span ? 7 : 22)*s, tile_x+tile_w, top+(span ? 33 : 32)*s);
                painter_.Glass().Widget(GlassWidget::Sheet, tile, {});
                text_at(l10n::Get(kTuneLabels[r]), D2D1::RectF(tile_x+12*s, span ? top : top-21*s, tile_x+tile_w-10*s,
                        span ? top + kSegDip*s : top-s), seg_bold_.get(), theme.text, lead);
            } else text_at(l10n::Get(kTuneLabels[r]), D2D1::RectF(left, top, right, top + kSegDip * s), body_.get(), theme.text, lead);
            if (r == 0 && !theme_state_.mode_note.empty()) {
                text_at(theme_state_.mode_note, D2D1::RectF(glass ? tile_x+6*s : left, top, glass ? tile_x+tile_w-6*s : right, top + kSegDip * s), seg_.get(), theme.text_disabled,
                        DWRITE_TEXT_ALIGNMENT_TRAILING);
                continue;
            }
            const auto& rcs = tune_rc_[static_cast<size_t>(r)];
            const int options = TuneOptions(r);
            const auto track = D2D1::RectF(rcs[0].left, top, rcs[static_cast<size_t>(options-1)].right, top + kSegDip*s);
            // 有禁用项的行仍由 Pulse 画字（库的分段控件没有单项禁用）。
            std::wstring joined;
            if (theme_state_.tune_disabled[static_cast<size_t>(r)] == 0)
                for (int k = 0; k < options; ++k) joined += (k ? L"\n" : L"") + l10n::Get(kTuneText[r][k]);
            const bool whole = glass && painter_.Glass().Widget(GlassWidget::Segmented, track, {}, {},
                static_cast<float>(theme_state_.tune[r]), options, joined);
            if (!whole) painter_.DrawSegmentedTrack(track);
            for (int k = 0; k < options && !(whole && !joined.empty()); ++k) {
                fluent::SegmentedItemSpec item{};
                item.bounds = rcs[static_cast<size_t>(k)];
                const std::wstring text = l10n::Get(kTuneText[r][k]);
                item.text = text;
                item.shared_track = true;
                item.text_format = seg_.get();
                item.selected_format = seg_bold_.get();
                item.neutral_selected = true;
                item.position = k == 0 ? fluent::SegmentPosition::First
                              : k == options - 1 ? fluent::SegmentPosition::Last : fluent::SegmentPosition::Middle;
                item.state.selected = item.state.checked = theme_state_.tune[static_cast<size_t>(r)] == k;
                item.state.enabled = (theme_state_.tune_disabled[static_cast<size_t>(r)] & (1u << k)) == 0;
                item.state.hovered = item.state.enabled && hover_.kind == HitKind::Tune && hover_.index == r && hover_.value == k;
                item.state.pressed = item.state.hovered && pressed_ == hover_;
                if (whole) {
                    if (item.state.hovered && !item.state.selected)
                        painter_.Glass().Draw(GlassPart::Hover, item.bounds, item.state.pressed);
                    text_at(text, item.bounds, item.state.selected ? seg_bold_.get() : seg_.get(),
                        !item.state.enabled ? theme.text_disabled : item.state.selected ? theme.text : theme.text_secondary,
                        DWRITE_TEXT_ALIGNMENT_CENTER);
                } else painter_.DrawTrackSegment(item);
            }
            if (r == kTuneIcons) {
                // 线宽 1.25–2.25: its caption, a track filled up to the value and a thumb.
                text_at(l10n::Get(Sid::ThemeFlyStroke), stroke_label_rc_, seg_.get(), theme.text_secondary,
                        DWRITE_TEXT_ALIGNMENT_TRAILING);
                const D2D1_RECT_F g = stroke_rc_;
                const float t = std::clamp(static_cast<float>(theme_state_.icon_stroke - 125) / 100.0f, 0.0f, 1.0f);
                if (glass && painter_.Glass().Widget(GlassWidget::Slider,
                        D2D1::RectF(g.left-3.56f*s, g.top+5*s, g.right+3.56f*s, g.bottom-5*s),
                        {.hovered = hover_.kind == HitKind::Size, .pressed = pressed_.kind == HitKind::Size},
                        theme.accent, t, 5)) continue;
                const float cy = (g.top + g.bottom) * 0.5f, th = 4.0f * s, knob = 7.0f * s;
                const float x0 = g.left + knob, x1 = g.right - knob;
                const float x = x0 + (x1 - x0) * t;
                fill(D2D1::RectF(x0, cy - th / 2, x1, cy + th / 2), Alpha(theme.text, hc ? 0.6f : 0.16f), th / 2);
                if (x > x0) fill(D2D1::RectF(x0, cy - th / 2, x, cy + th / 2), theme.accent, th / 2);
                const bool hot = hover_.kind == HitKind::Size || pressed_.kind == HitKind::Size;
                brush_->SetColor(hc ? theme.bg : ink_dark ? D2D1::ColorF(0x454545) : D2D1::ColorF(0xFFFFFF));
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), knob, knob), brush_.get());
                brush_->SetColor(stroke);
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), knob - line_w * 0.5f, knob - line_w * 0.5f), brush_.get(), line_w);
                brush_->SetColor(theme.accent);
                const float inner = (hot ? 4.5f : 3.5f) * s;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), inner, inner), brush_.get());
            }
        }
    } else {
        // 当前组合 · 每一部分可以来自不同的包.
        {
            const float t = mix_head_y_, b = t + 16.0f * s;
            const std::wstring head = l10n::Get(Sid::ThemeFlyMixHead);
            text_at(head, D2D1::RectF(left, t, right, b), caption_bold_.get(), theme.text_secondary, lead);
            text_at(l10n::Get(Sid::ThemeFlyMixHint), D2D1::RectF(left + Measure(head, caption_bold_.get()) + 8.0f * s, t, right, b),
                    kbd_.get(), theme.text_disabled, lead);
        }
        for (int r = 0; r < kThemeMixRows; ++r) {
            const float top = mix_y_[static_cast<size_t>(r)];
            const bool grid = glass && mix_y_[0] == mix_y_[1];
            if (grid) {
                const float tile_w = (right-left-10*s)*0.5f;
                const float x = left + (r % 2) * (tile_w + 10*s);
                painter_.Glass().Widget(GlassWidget::Sheet, D2D1::RectF(x, top, x+tile_w, top+62*s), {});
                text_at(l10n::Get(kMixLabels[r]), D2D1::RectF(x+13*s, top+5*s, x+tile_w-8*s, top+27*s),
                        seg_bold_.get(), theme.text, lead);
            } else {
                text_at(l10n::Get(kMixLabels[r]), D2D1::RectF(left, top, left + kMixLabelDip * s, top + kMixRowDip * s), seg_.get(),
                        theme.text_secondary, lead);
            }
            const auto& chips = theme_state_.mix[static_cast<size_t>(r)];
            const auto& rcs = mix_rc_[static_cast<size_t>(r)];
            for (size_t i = 0; i < chips.size() && i < rcs.size(); ++i) {
                const ThemeMixChip& chip = chips[i];
                const D2D1_RECT_F rc = rcs[i];
                const float radius = (rc.bottom - rc.top) * 0.5f;
                const bool hot = hover_.kind == HitKind::Mix && hover_.index == r && hover_.value == static_cast<int>(i);
                if (glass) {
                    // 与布局面板的芯片同一个库按钮：选中是它自己的 selected 态，不再是旧的 Selected 片。
                    painter_.Glass().Widget(GlassWidget::Button, rc, {.hovered = hot, .selected = chip.selected});
                } else if (chip.selected) {
                    const D2D1_COLOR_F chip_fill = frame_optical_
                        ? (ink_dark ? Alpha(D2D1::ColorF(1, 1, 1, 1), 0.14f) : Alpha(D2D1::ColorF(1, 1, 1, 1), 0.55f))
                        : theme.surface_card;
                    fill(rc, chip_fill, radius);
                    ring(rc, stroke, radius, line_w);
                } else if (hot) {
                    fill(rc, theme.fill_hover, radius);
                }
                float tx = rc.left + 8.0f * s;
                if (chip.has_dot) {
                    brush_->SetColor(chip.dot);
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tx + 4.0f * s, (rc.top + rc.bottom) * 0.5f), 4.0f * s, 4.0f * s),
                                    brush_.get());
                    tx += 13.0f * s;
                }
                text_at(chip.name, D2D1::RectF(tx, rc.top, rc.right, rc.bottom), chip.selected ? seg_bold_.get() : seg_.get(),
                        chip.selected ? theme.text : theme.text_secondary, lead);
            }
        }
    }

    // .ffoot: 安装主题包… and 更多外观设置 (设置 › 外观; 编辑布局 lives in the 界面 flyout).
    brush_->SetColor(theme.stroke_divider);
    dc->FillRectangle(D2D1::RectF(card_rc.left + line_w, footer_y_, card_rc.right - line_w, footer_y_ + line_w), brush_.get());
    fluent::ButtonSpec install{};
    install.bounds = install_rc_;
    const std::wstring install_text = l10n::Get(Sid::ThemeFlyInstall);
    install.text = install_text;
    install.glyph = L"\xE896";
    install.text_format = lead_.get();
    install.quiet_text = true;
    install.state.hovered = hover_.kind == HitKind::Install;
    install.state.pressed = install.state.hovered && pressed_.kind == HitKind::Install;
    painter_.DrawButton(install);
    fluent::ButtonSpec edit{};
    edit.bounds = edit_rc_;
    const std::wstring edit_text = l10n::Get(Sid::ThemeFlyMoreSettings);
    edit.text = edit_text;
    edit.glyph = L"\xE713";
    edit.text_format = lead_.get();
    edit.state.hovered = hover_.kind == HitKind::Edit;
    edit.state.pressed = edit.state.hovered && pressed_.kind == HitKind::Edit;
    painter_.DrawButton(edit);
}

LayoutPanel::Hit LayoutPanel::HitTestTheme(float x, float y) const {
    for (int i = 0; i < kTabCount; ++i)
        if (InsideRect(theme_tab_rc_[static_cast<size_t>(i)], x, y)) return {HitKind::ThemeTab, i, -1};
    if (theme_state_.tab == 0) {
        for (size_t i = 0; i < theme_card_rc_.size(); ++i)
            if (InsideRect(theme_card_rc_[i], x, y)) return {HitKind::ThemeCard, static_cast<int>(i), -1};
    } else if (theme_state_.tab == 1) {
        if (InsideRect(D2D1::RectF(stroke_rc_.left - 4.0f * scale_, stroke_rc_.top, stroke_rc_.right + 4.0f * scale_, stroke_rc_.bottom),
                       x, y))
            return {HitKind::Size, -1, StrokeValueAt(x)};
        for (int r = 0; r < kThemeTuneRows; ++r)
            for (int k = 0; k < TuneOptions(r); ++k)
                if (InsideRect(tune_rc_[static_cast<size_t>(r)][static_cast<size_t>(k)], x, y))
                    return (theme_state_.tune_disabled[static_cast<size_t>(r)] & (1u << k)) != 0 ? Hit{}
                                                                                                : Hit{HitKind::Tune, r, k};
    } else {
        for (int r = 0; r < kThemeMixRows; ++r)
            for (size_t i = 0; i < mix_rc_[static_cast<size_t>(r)].size(); ++i)
                if (InsideRect(mix_rc_[static_cast<size_t>(r)][i], x, y)) return {HitKind::Mix, r, static_cast<int>(i)};
    }
    if (InsideRect(install_rc_, x, y)) return {HitKind::Install, -1, -1};
    if (InsideRect(edit_rc_, x, y)) return {HitKind::Edit, -1, -1};
    return {};
}

int LayoutPanel::StrokeValueAt(float x) const {
    const float knob = 7.0f * scale_;
    const float x0 = stroke_rc_.left + knob, x1 = stroke_rc_.right - knob;
    const float t = std::clamp((x - x0) / (std::max)(1.0f, x1 - x0), 0.0f, 1.0f);
    return 125 + static_cast<int>(std::lround(t * 4.0f)) * 25;
}

}  // namespace pulse::ui
