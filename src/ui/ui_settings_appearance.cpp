// ui_settings_appearance.cpp — draws 外观 (settings page 0) from the rows that
// LayoutSettingsAppearance (settings_appearance_layout.h) lays out: one centred
// column of sheets, each row an icon tile, a title over its description and one
// trailing control. DrawSettingsCore has already painted the section titles,
// the sheets, the dependent bands and the hairlines; this paints the rows.
#include "../common/windows_compat.h"
#include "ui_renderer.h"
#include "ui_renderer_internal.h"
#include "settings_glass_controls.h"
#include "window_glass_theme.h"
#include "window_helpers.h"
#include "bloom_accent_picker.h"
#include "../common/localization.h"
#include "../common/text_format.h"
#include <algorithm>
#include <cmath>

namespace pulse::ui {

namespace {
constexpr float kGalleryThumbRadius = 12.0f;   // window-effect tiles in the gallery
// Motion keys of the page's segmented controls (disjoint from the other pages').
constexpr int kSegTheme = 140100, kSegGlassStyle = 140101, kSegGlassRate = 140102,
              kSegTextRender = 140103, kSegFontSize = 140104;
}  // namespace

void MainRenderer::DrawSettingsAppearance(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme) {
    using I = l10n::StringId;
    using H = HitTestResult;
    auto* dc = compositor_->Dc();
    const auto lay = MakeSettingsLayout(vm, rect, scale_, title_bar_height_, status_height_, &painter_);
    const float s = scale_;
    const bool dark_ui = ThemeIsDark(theme);
    const bool glass_mode = painter_.GlassMode();
    const bool liquid = glass_style_.Active();
    const SettingsGlassControls controls{painter_, vm, settings_segment_motion_, motion_frame_, motion_now_, motion_frame_wanted_};
    using Group = SettingsGlassControls::Group;
    const auto column = SettingsPageColumn(lay, s);
    const float text_left = column.left + kSettingsRowTextDip * s;
    const D2D1_COLOR_F raw_accent = (glass_mode && glass_base_theme_.accent.a > 0.01f) ? glass_base_theme_.accent : theme.accent;
    const D2D1_COLOR_F accent_ink = glass_mode ? GlassAccentInk(theme.accent, dark_ui) : theme.accent;
    auto shown = [&](const D2D1_RECT_F& r) { return r.bottom > r.top && VisibleInContent(r, lay.content, 8 * s); };
    auto dim_begin = [&](bool dim) {
        if (dim) dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
            D2D1::IdentityMatrix(), 0.42f, nullptr, D2D1_LAYER_OPTIONS1_NONE), nullptr);
        return dim;
    };
    auto dim_end = [&](bool dim) { if (dim) dc->PopLayer(); };
    // A control sits under the text when the row had to grow for it.
    auto below = [&](const D2D1_RECT_F& row, const D2D1_RECT_F& control) { return control.top > row.top + 40 * s; };
    auto text_edge = [&](const D2D1_RECT_F& row, const D2D1_RECT_F& control) {
        return control.right <= control.left || below(row, control) ? row.right - 16 * s : control.left - 14 * s;
    };

    // ---- the row: icon tile, title, description -------------------------------
    auto row_text = [&](D2D1_RECT_F r, const std::wstring& title, const std::wstring& desc, const wchar_t* icon,
                        float right, float x = 0.0f) {
        if (!shown(r)) return;
        const float cy = r.top + kSettingsRowDip * 0.5f * s;
        const bool sub = r.left > column.left + 1.0f;
        // 「助手刚改的」: an accent tint and a short bar at the row's left edge.
        if (std::find(vm.settings_ai_marks.begin(), vm.settings_ai_marks.end(), title) != vm.settings_ai_marks.end()) {
            painter_.FillRoundedRect({r.left + 3 * s, r.top + 3 * s, r.right - 3 * s, r.bottom - 3 * s}, 12 * s, WithAlpha(theme.accent, 0.08f));
            painter_.FillRoundedRect({r.left + 4 * s, cy - 14 * s, r.left + 7 * s, cy + 14 * s}, 1.5f * s, theme.accent);
        }
        if (icon && icon[0] && !sub && x <= 0.0f) {
            const auto tile = D2D1::RectF(r.left + 16 * s, cy - 16 * s, r.left + 48 * s, cy + 16 * s);
            if (IsHighContrast()) {
                painter_.StrokeRoundedRect(tile, 10 * s, theme.stroke_card);
            } else {
                painter_.FillRoundedRect(tile, 10 * s, dark_ui ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.075f)
                                                               : D2D1::ColorF(1.0f, 1.0f, 1.0f, glass_mode ? 0.70f : 0.92f));
                painter_.StrokeRoundedRect(tile, 10 * s, dark_ui ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)
                                                                 : D2D1::ColorF(0.11f, 0.24f, 0.43f, 0.09f));
            }
            painter_.DrawGlyph(icon, D2D1::RectF(tile.left + 8 * s, tile.top + 8 * s, tile.right - 8 * s, tile.bottom - 8 * s),
                               theme.text_secondary);
        }
        const float left = x > 0.0f ? x : text_left;
        const float width = (std::max)(40 * s, right - left);
        const float title_top = desc.empty() ? cy - 11 * s : cy - 21 * s;
        ComPtr<IDWriteTextLayout> layout;
        auto* dw = compositor_->DwriteFactory();
        if (SUCCEEDED(dw->CreateTextLayout(title.c_str(), static_cast<UINT32>(title.size()), compositor_->TextFormat(),
                                           width, 22 * s, &layout))) {
            const DWRITE_TEXT_RANGE all{0, static_cast<UINT32>(title.size())};
            layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, all);
            layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(layout.get(), &ellipsis))) {
                const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                layout->SetTrimming(&trimming, ellipsis.get());
            }
            MakeBrush(dc, theme.text, brText_);
            compositor_->DrawTextLayout(D2D1::Point2F(left, title_top), layout.get(), brText_.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (desc.empty()) return;
        const float desc_top = cy + 1 * s;
        if (liquid) {
            MakeBrush(dc, theme.text_secondary, brTextSecondary_);
            DrawGlassTextEndEllipsis(compositor_->SmallFormat(), brTextSecondary_.get(), desc, left, desc_top, width, 19 * s);
        } else {
            painter_.DrawText(desc, D2D1::RectF(left, desc_top, left + width, desc_top + 19 * s), compositor_->SmallFormat(),
                              theme.text_secondary);
        }
    };
    auto hover_row = [&](D2D1_RECT_F r, bool hot) {
        if (!hot || !shown(r)) return;
        const auto plate = D2D1::RectF(r.left + 4 * s, r.top + 3 * s, r.right - 4 * s, r.bottom - 3 * s);
        if (!glass_style_.Widget(GlassWidget::MenuItem, plate, {.hovered = true, .pressed = vm.button_pressed}))
            painter_.FillRoundedRect(plate, 12 * s, theme.fill_hover);
    };

    // ---- trailing controls ------------------------------------------------------
    // Equal segments; liquid glass draws the library's segmented control.
    auto segments = [&](const D2D1_RECT_F* cells, int count, const I* labels, int active, H::Region region,
                        const int* hits, int key, unsigned disabled = 0) {
        if (cells[0].right <= cells[0].left || !shown(cells[0])) return;
        const auto track = D2D1::RectF(cells[0].left, cells[0].top, cells[count - 1].right, cells[0].bottom);
        if (liquid && active >= 0 &&
            glass_style_.Widget(GlassWidget::Segmented, track, {}, {}, static_cast<float>(active), count)) {
            for (int i = 0; i < count; ++i) {
                const bool enabled = (disabled & (1u << i)) == 0;
                if (enabled && active != i && IsHovered(vm, region, hits[i])) glass_style_.Draw(GlassPart::Hover, cells[i]);
                painter_.DrawText(l10n::Get(labels[i]), cells[i], compositor_->TextFormat(),
                    !enabled ? theme.text_disabled : active == i ? theme.text : theme.text_secondary,
                    fluent::HorizontalAlignment::Center);
            }
            return;
        }
        painter_.DrawSegmentedTrack(track);
        if (active >= 0) DrawSettingsSegmentPlate(key, active, cells[active], (disabled & (1u << active)) == 0);
        for (int i = 0; i < count; ++i) {
            fluent::SegmentedItemSpec item{};
            item.bounds = cells[i];
            item.text = l10n::Get(labels[i]);
            item.suppress_plate = active == i;
            item.state.enabled = (disabled & (1u << i)) == 0;
            item.state.checked = active == i;
            item.state.hovered = item.state.enabled && IsHovered(vm, region, hits[i]);
            item.state.pressed = item.state.hovered && vm.button_pressed;
            item.shared_track = true;
            item.position = i == 0 ? fluent::SegmentPosition::First : i == count - 1 ? fluent::SegmentPosition::Last
                                                                                   : fluent::SegmentPosition::Middle;
            painter_.DrawSegmentedItem(item);
        }
    };
    auto segmented_row = [&](D2D1_RECT_F r, const D2D1_RECT_F* cells, int count, const I* labels, int active,
                             H::Region region, const int* hits, int key, I title, const std::wstring& desc,
                             const wchar_t* icon) {
        if (!shown(r)) return;
        row_text(r, l10n::Get(title), desc, icon, text_edge(r, cells[0]));
        segments(cells, count, labels, active, region, hits, key);
    };
    auto toggle = [&](D2D1_RECT_F r, I title, I desc, const wchar_t* icon, bool on, int hit, bool enabled = true) {
        if (!shown(r)) return;
        hover_row(r, enabled && IsHovered(vm, H::SettingsToggle, hit));
        const float cy = r.top + kSettingsRowDip * 0.5f * s;
        const auto knob = D2D1::RectF(r.right - 60 * s, cy - 16 * s, r.right - 16 * s, cy + 16 * s);
        row_text(r, l10n::Get(title), l10n::Get(desc), icon, knob.left - 14 * s);
        fluent::ControlState state{};
        state.checked = on;
        state.enabled = enabled;
        state.hovered = enabled && IsHovered(vm, H::SettingsToggle, hit);
        controls.Switch(state, Group::Toggle, hit);
        painter_.DrawSwitch(knob, L"", state);
    };
    auto dropdown = [&](D2D1_RECT_F r, D2D1_RECT_F c, I title, I desc, const std::wstring& value, int id, const wchar_t* icon) {
        if (!shown(r)) return;
        row_text(r, l10n::Get(title), l10n::Get(desc), icon, text_edge(r, c));
        fluent::ButtonSpec control{};
        control.bounds = c;
        control.text = value;
        control.drop_down = true;
        control.state.hovered = IsHovered(vm, H::SettingsDropdown, id);
        control.state.pressed = control.state.hovered && vm.button_pressed;
        painter_.DrawButton(control);
    };
    auto disclosure = [&](D2D1_RECT_F r, I title, I desc, int bit) {
        if (!shown(r)) return;
        hover_row(r, IsHovered(vm, H::SettingsDisclosure, bit));
        const float cy = r.top + kSettingsRowDip * 0.5f * s;
        row_text(r, l10n::Get(title), l10n::Get(desc), nullptr, r.right - 52 * s);
        painter_.DrawGlyph((vm.settings_expanded & (1u << bit)) ? L"\xE70D" : L"\xE76C",
                           D2D1::RectF(r.right - 34 * s, cy - 8 * s, r.right - 18 * s, cy + 8 * s), theme.text_secondary);
    };
    // A continuous slider: accent fill, thumb, optional named ticks under it, value at the right.
    auto slider = [&](D2D1_RECT_F r, const D2D1_RECT_F* cells, int value, int max_value, const int* ticks,
                      const I* tick_labels, H::Region hit, I title, const std::wstring& desc, const wchar_t* unit,
                      const wchar_t* icon, int min_value = 0, const wchar_t* value_text = nullptr,
                      float value_w = 50.0f, int hover_id = -1) {
        if (!shown(r)) return;
        row_text(r, l10n::Get(title), desc, icon, text_edge(r, cells[0]));
        const auto g = SettingsSlider(cells, s, value_w);
        const bool hot = IsHovered(vm, hit, hover_id);
        const float span = (std::max)(1.0f, g.right - g.left);
        const float range = static_cast<float>((std::max)(1, max_value - min_value));
        const auto x_of = [&](int v) { return g.left + span * std::clamp(static_cast<float>(v - min_value) / range, 0.0f, 1.0f); };
        const float x = x_of(value);
        const auto rail = D2D1::RectF(g.left - 9 * s, g.cy - 7 * s, g.right + 9 * s, g.cy + 7 * s);
        const bool glass_slider = glass_style_.Widget(GlassWidget::Slider, rail, {true, hot, hot && vm.button_pressed},
                                                      theme.accent, (x - g.left) / span);
        if (glass_slider && !dark_ui) {
            MakeBrush(dc, WithAlpha(theme.text, 0.24f), brStrokeCard_);
            dc->DrawRoundedRectangle(GlassSliderThumb(rail, (x - g.left) / span), brStrokeCard_.get(), (std::max)(1.0f, 0.75f * s));
        }
        if (!glass_slider) {
            const float th = 4 * s;
            MakeBrush(dc, WithAlpha(theme.text, 0.16f), brFillHover_);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(g.left, g.cy - th / 2, g.right, g.cy + th / 2), th / 2, th / 2), brFillHover_.get());
            MakeBrush(dc, theme.accent, brAccent_);
            if (x > g.left)
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(g.left, g.cy - th / 2, x, g.cy + th / 2), th / 2, th / 2), brAccent_.get());
        }
        for (int i = 0; ticks && i < 3; ++i) {
            if (ticks[i] < 0) continue;
            const float tx = x_of(ticks[i]);
            const bool at_start = ticks[i] <= min_value, at_end = ticks[i] >= max_value;
            MakeBrush(dc, WithAlpha(theme.text_secondary, value == ticks[i] ? 0.9f : 0.55f), brTextSecondary_);
            if (!at_start) dc->FillRectangle(D2D1::RectF(tx - 0.5f * s, g.cy + 5 * s, tx + 0.5f * s, g.cy + 8 * s), brTextSecondary_.get());
            const auto lr = at_start ? D2D1::RectF(g.left - 9 * s, g.cy + 8 * s, g.left + 60 * s, g.cy + 22 * s)
                          : at_end   ? D2D1::RectF(g.right - 60 * s, g.cy + 8 * s, g.right + 9 * s, g.cy + 22 * s)
                                     : D2D1::RectF(tx - 34 * s, g.cy + 8 * s, tx + 34 * s, g.cy + 22 * s);
            painter_.DrawText(l10n::Get(tick_labels[i]), lr, compositor_->SmallFormat(),
                value == ticks[i] ? theme.text : theme.text_secondary,
                at_start ? fluent::HorizontalAlignment::Left : at_end ? fluent::HorizontalAlignment::Right
                                                                      : fluent::HorizontalAlignment::Center);
        }
        if (!glass_slider) {
            MakeBrush(dc, glass_mode ? (dark_ui ? HexColor(0x28303D) : HexColor(0xFFFFFF)) : WithAlpha(theme.surface_card, 1.0f), brFillInput_);
            MakeBrush(dc, theme.stroke_card, brStrokeCard_);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, g.cy), 9 * s, 9 * s), brFillInput_.get());
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, g.cy), 9 * s, 9 * s), brStrokeCard_.get(), 1);
            const float inner = (hot ? 6.0f : 5.0f) * s;
            MakeBrush(dc, theme.accent, brAccent_);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, g.cy), inner, inner), brAccent_.get());
        }
        painter_.DrawText(value_text ? std::wstring(value_text) : std::to_wstring(value) + unit,
            D2D1::RectF(g.right + 10 * s, g.cy - 10 * s, cells[2].right, g.cy + 10 * s),
            compositor_->TextFormat(), theme.text, fluent::HorizontalAlignment::Right);
    };

    // ==== 主题与颜色 =============================================================
    {
        const I names[] = {I::SettingsThemeLight, I::SettingsThemeDark, I::SettingsThemeSystem};
        const int values[] = {1, 2, 0};
        const int active = vm.settings_theme == 1 ? 0 : vm.settings_theme == 2 ? 1 : 2;
        segmented_row(lay.theme_row, lay.theme_tile, 3, names, active, H::SettingsTheme, values, kSegTheme,
                      I::SettingsTheme, l10n::Get(I::SettingsThemeDesc), L"\xE706");
    }
    if (shown(lay.accent_card)) {
        const auto& r = lay.accent_card;
        const auto buttons = AccentButtons(lay.accent_custom_button, s);
        const float controls_left = liquid ? buttons.choose.left : lay.accent_custom_button.left;
        const float first = lay.accent_swatch[0].left;
        row_text(r, l10n::Get(I::SettingsThemeColor), l10n::Get(I::SettingsThemeColorDesc), L"\xE790",
                 below(r, lay.accent_swatch[0]) ? r.right - 16 * s : (std::min)(first, controls_left) - 14 * s);
        const bool follow = vm.settings_bloom ? vm.settings_bloom->Follow() : true;
        const uint32_t chosen = vm.settings_bloom ? vm.settings_bloom->SelectedRgb() : 0u;
        const int pressed = vm.settings_bloom ? vm.settings_bloom->Pressed() : -1;
        bool matched = follow;
        const D2D1_COLOR_F hairline = dark_ui ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.12f);
        for (int k = 0; k < kAccentSwatchCount; ++k) {
            const auto& sw = lay.accent_swatch[k];
            if (sw.right <= sw.left) continue;
            const int dot = kAccentSwatchDot[k];
            const bool selected = dot == 0 ? follow : (!follow && BloomDotRgb(dot) == chosen);
            matched |= selected;
            const bool hot = IsHovered(vm, H::SettingsAccent, dot);
            const auto center = D2D1::Point2F((sw.left + sw.right) * 0.5f, (sw.top + sw.bottom) * 0.5f);
            const float radius = (sw.right - sw.left) * 0.5f * (pressed == dot ? 0.9f : hot ? 1.06f : 1.0f);
            const auto disc = D2D1::Ellipse(center, radius, radius);
            if (dot == 0) {
                // Follows Windows: a hue wheel, read as "any colour, from the system".
                D2D1_GRADIENT_STOP stops[7]{};
                for (int i = 0; i < 7; ++i) stops[i] = {i / 6.0f, BloomHsl(i * 60.0f + 200.0f, 0.70f, 0.58f)};
                ComPtr<ID2D1GradientStopCollection> collection;
                ComPtr<ID2D1LinearGradientBrush> wheel;
                dc->CreateGradientStopCollection(stops, 7, &collection);
                if (collection.get())
                    dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(center.x - radius, center.y - radius), D2D1::Point2F(center.x + radius, center.y + radius)),
                        collection.get(), &wheel);
                if (wheel.get()) dc->FillEllipse(disc, wheel.get());
                MakeBrush(dc, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), brFillInput_);
                dc->FillEllipse(D2D1::Ellipse(center, radius * 0.36f, radius * 0.36f), brFillInput_.get());
            } else {
                MakeBrush(dc, BloomDotColor(dot), brAccent_);
                dc->FillEllipse(disc, brAccent_.get());
            }
            MakeBrush(dc, hairline, brStrokeCard_);
            dc->DrawEllipse(disc, brStrokeCard_.get(), 1.0f);
            if (selected) {
                MakeBrush(dc, accent_ink, brAccent_);
                const float ring = (sw.right - sw.left) * 0.5f + 3.5f * s;
                dc->DrawEllipse(D2D1::Ellipse(center, ring, ring), brAccent_.get(), 2.0f * s);
            }
        }
        // 自定义: the well with the custom colour, and the key that opens its sliders.
        const bool open = (vm.settings_expanded & 32u) != 0;
        const int* hsl = vm.settings_accent_hsl;
        const auto custom = BloomHsl(static_cast<float>(hsl[0]), hsl[1] / 100.0f, hsl[2] / 100.0f);
        if (liquid) {
            const auto& well = buttons.choose;
            const bool hover = IsHovered(vm, H::SettingsAccentCustom, 1);
            glass_style_.Widget(GlassWidget::Button, well, {.hovered = hover, .checked = !matched});
            const auto dot = D2D1::RectF(well.left + 7 * s, well.top + 6 * s, well.left + 27 * s, well.bottom - 6 * s);
            // A solid dot: a glass swatch would stack on the glass button and is refused.
            painter_.FillRoundedRect(dot, 10 * s, matched ? custom : theme.accent);
            painter_.StrokeRoundedRect(dot, 10 * s, hairline);
            painter_.DrawText(l10n::Get(I::AccentCustom), D2D1::RectF(dot.right + 3 * s, well.top, well.right - 7 * s, well.bottom),
                              compositor_->TextFormat(), theme.text, fluent::HorizontalAlignment::Center);
            fluent::ButtonSpec adjust{};
            adjust.bounds = buttons.adjust;
            adjust.icon_only = true;
            adjust.glyph = open ? L"\xE70E" : L"\xE9E9";
            adjust.state.hovered = IsHovered(vm, H::SettingsAccentCustom, 0);
            adjust.state.pressed = adjust.state.hovered && vm.button_pressed;
            painter_.DrawButton(adjust);
        } else {
            fluent::ControlState st{};
            st.hovered = IsHovered(vm, H::SettingsAccentCustom, 0);
            st.pressed = st.hovered && vm.button_pressed;
            st.checked = !matched;
            painter_.DrawButton({lay.accent_custom_button, l10n::Get(open ? I::AccentCustomDone : I::AccentCustom),
                                 open ? L"\xE70E" : L"\xE9E9", fluent::ButtonKind::Standard, st});
        }
        // 主题色 › 自定义: the preview chip and hue / saturation / lightness on gradient tracks.
        if (shown(lay.accent_custom_head)) {
            const auto& head = lay.accent_custom_head;
            const auto& swatch = lay.accent_custom_swatch;
            row_text(head, l10n::Get(I::AccentCustomTitle), l10n::Get(I::AccentCustomDesc), nullptr, text_edge(head, swatch));
            const auto chip = D2D1::RectF(swatch.left, swatch.top, swatch.left + (swatch.bottom - swatch.top), swatch.bottom);
            painter_.FillRoundedRect(chip, 8 * s, custom);
            painter_.StrokeRoundedRect(chip, 8 * s, hairline);
            wchar_t hex[16]{};
            swprintf_s(hex, L"#%02X%02X%02X", static_cast<unsigned>(std::lround(custom.r * 255)),
                       static_cast<unsigned>(std::lround(custom.g * 255)), static_cast<unsigned>(std::lround(custom.b * 255)));
            painter_.DrawText(hex, D2D1::RectF(chip.right + 10 * s, swatch.top, swatch.right, swatch.bottom), compositor_->TextFormat(), theme.text);
        }
        const I names[] = {I::AccentHue, I::AccentSaturation, I::AccentLightness};
        for (int i = 0; i < 3; ++i) {
            const auto& slider_row = lay.accent_slider_row[i];
            if (!shown(slider_row)) continue;
            const auto* cells = lay.accent_slider_cells[i];
            row_text(slider_row, l10n::Get(names[i]), L"", nullptr, text_edge(slider_row, cells[0]));
            const auto geom = SettingsSlider(cells, s);
            const float cy = geom.cy;
            const int max_value = i == 0 ? 360 : 100;
            // The hue track stays readable for greys.
            const float hs = static_cast<float>((std::max)(hsl[1], 55)), hl = static_cast<float>(std::clamp(hsl[2], 35, 65));
            D2D1_GRADIENT_STOP stops[7]{};
            for (int k = 0; k < 7; ++k) {
                const float pos = k / 6.0f;
                stops[k].position = pos;
                stops[k].color = i == 0 ? BloomHsl(360 * pos, hs / 100.0f, hl / 100.0f)
                               : i == 1 ? BloomHsl(static_cast<float>(hsl[0]), pos, hsl[2] / 100.0f)
                                        : BloomHsl(static_cast<float>(hsl[0]), hsl[1] / 100.0f, pos);
            }
            ComPtr<ID2D1GradientStopCollection> collection;
            ComPtr<ID2D1LinearGradientBrush> gradient;
            dc->CreateGradientStopCollection(stops, 7, &collection);
            if (collection.get())
                dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(geom.left, cy), D2D1::Point2F(geom.right, cy)),
                                              collection.get(), &gradient);
            const auto track = D2D1::RoundedRect(D2D1::RectF(geom.left - 5 * s, cy - 4 * s, geom.right + 5 * s, cy + 4 * s), 4 * s, 4 * s);
            if (gradient.get()) dc->FillRoundedRectangle(track, gradient.get());
            MakeBrush(dc, WithAlpha(theme.text, 0.12f), brStrokeCard_);
            dc->DrawRoundedRectangle(track, brStrokeCard_.get(), 1);
            const float thumb_x = geom.left + (geom.right - geom.left) * std::clamp(static_cast<float>(hsl[i]) / max_value, 0.0f, 1.0f);
            MakeBrush(dc, glass_mode ? (dark_ui ? HexColor(0x28303D) : HexColor(0xFFFFFF)) : WithAlpha(theme.surface_card, 1.0f), brFillInput_);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, cy), 10 * s, 10 * s), brFillInput_.get());
            MakeBrush(dc, theme.stroke_card, brStrokeCard_);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, cy), 10 * s, 10 * s), brStrokeCard_.get(), 1);
            MakeBrush(dc, custom, brAccent_);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, cy), 6.5f * s, 6.5f * s), brAccent_.get());
            painter_.DrawText(std::to_wstring(hsl[i]) + (i == 0 ? L"\x00B0" : L"%"),
                D2D1::RectF(geom.right + 10 * s, cy - 10 * s, cells[2].right, cy + 10 * s),
                compositor_->TextFormat(), theme.text, fluent::HorizontalAlignment::Right);
        }
    }
    dropdown(lay.theme_pack_card, lay.theme_pack_choice, I::SettingsThemePack, I::SettingsThemePackDesc,
             vm.settings_theme_pack_label, 14, L"\xE7B8");
    dropdown(lay.icon_theme_card, lay.icon_theme_choice, I::SettingsIconTheme, I::SettingsIconThemeDesc,
             vm.settings_icon_theme_label, 15, L"\xE8B7");

    // ==== 材质 ===================================================================
    if (shown(lay.effect_card)) {
        row_text(lay.effect_card, l10n::Get(I::SettingsWindowEffect),
                 l10n::Get(WindowEffectSupported(WindowEffect::Mica) ? I::SettingsWindowEffectDesc : I::EffectUnavailable),
                 L"\xE81E", lay.effect_card.right - 16 * s);
        const I effects[] = {I::EffectNone, I::EffectAcrylic, I::EffectMica, I::EffectMicaAlt, I::EffectLiquidGlass};
        for (int i = 0; i < kWindowEffectCount; ++i) {
            const auto r = lay.effect_row[i];
            auto preview = r;
            preview.bottom -= 22 * s;
            const bool enabled = WindowEffectSupported(static_cast<WindowEffect>(i));
            const bool selected = i == static_cast<int>(SupportedWindowEffect(vm.window_effect));
            const bool hovered = enabled && IsHovered(vm, H::SettingsEffect, i);
            const float radius = kGalleryThumbRadius * s;
            if (!DrawWindowEffectThumb(preview, i, vm.dark, enabled, kGalleryThumbRadius, raw_accent, vm.window_glass)) {
                MakeBrush(dc, theme.surface_title, brFillHover_);
                dc->FillRoundedRectangle(D2D1::RoundedRect(preview, radius, radius), brFillHover_.get());
            }
            const float emphasis = controls.Fraction(Group::Effects, i, selected, enabled);
            const auto idle = hovered ? theme.text_secondary : (dark_ui ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f) : theme.stroke_card);
            const float ring_w = (1.0f + (std::max)(emphasis, hovered ? 0.25f : 0.0f)) * s;
            const float inset = ring_w * 0.5f;
            MakeBrush(dc, SettingsGlassControls::Edge(idle, accent_ink, emphasis), brStrokeCard_);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(preview.left + inset, preview.top + inset, preview.right - inset, preview.bottom - inset),
                (std::max)(0.0f, radius - inset), (std::max)(0.0f, radius - inset)), brStrokeCard_.get(), ring_w);
            if (selected && liquid) {
                glass_style_.Widget(GlassWidget::Check, {preview.right - 20 * s, preview.bottom - 20 * s, preview.right - 4 * s, preview.bottom - 4 * s},
                                    {.checked = true}, raw_accent);
            } else if (selected) {
                const auto center = D2D1::Point2F(preview.right - 10 * s, preview.bottom - 10 * s);
                MakeBrush(dc, vm.dark ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.42f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.88f), brFillInput_);
                dc->FillEllipse(D2D1::Ellipse(center, 8 * s, 8 * s), brFillInput_.get());
                MakeBrush(dc, raw_accent, brAccent_);
                dc->FillEllipse(D2D1::Ellipse(center, 6.8f * s, 6.8f * s), brAccent_.get());
                const D2D1_COLOR_F check = (glass_mode && glass_base_theme_.accent_text.a > 0.01f) ? glass_base_theme_.accent_text : theme.accent_text;
                DrawIconText(center.x - 5.5f * s, center.y - 5.5f * s, 11 * s, 11 * s, L"\xE73E", L"", check, 0.6f);
            }
            const D2D1_COLOR_F ink = !enabled ? theme.text_disabled : selected ? accent_ink
                : glass_mode ? (dark_ui ? HexColor(0xFFFFFF, 0.94f) : HexColor(0x0B1018, 0.92f)) : theme.text_secondary;
            painter_.DrawText(l10n::Get(effects[i]), D2D1::RectF(r.left, preview.bottom + 3 * s, r.right, r.bottom),
                              compositor_->SmallFormat(), ink, fluent::HorizontalAlignment::Center);
        }
    }
    if (shown(lay.frame_look_card)) {
        // Only Acrylic / Mica have a frame to see through; inert while the backdrop is off.
        const I frames[] = {I::FrameLookSolid, I::FrameLookHalf, I::FrameLookClear};
        const int ticks[] = {0, 50, 100};
        const bool off = !vm.backdrop_enabled;
        const bool dim = dim_begin(off);
        slider(lay.frame_look_card, lay.frame_look_row, vm.frame_transparency, kFrameTransparencyMax, ticks, frames,
               H::SettingsFrameLook, I::SettingsFrameLook, l10n::Get(off ? I::SettingsFrameLookOff : I::SettingsFrameLookDesc),
               L"%", nullptr);
        dim_end(dim);
    }
    if (vm.window_effect == WindowEffect::LiquidGlass) {
        const auto& g = vm.window_glass;
        const auto source = sharp_underlay_active_ ? I::GlassSharpUnderlay
                          : (window_glass_ || !g.rate) ? I::GlassWallpaperSource : I::GlassSystemUnderlay;
        const auto style_desc = g.custom ? l10n::Get(I::GlassCustom) + L" \x00B7 " + l10n::Get(source) : l10n::Get(source);
        {
            const I styles[] = {I::GlassDrop, I::GlassClassic, I::GlassMist, I::GlassPrism};
            const int hits[] = {kGlassPresetHit, kGlassPresetHit + 1, kGlassPresetHit + 2, kGlassPresetHit + 3};
            int active = -1;
            for (int i = 0; i < 4; ++i) if (!g.custom && g.preset == kGlassPresetIds[i]) active = i;
            segmented_row(lay.glass_style, lay.glass_preset, 4, styles, active, H::SettingsToggle, hits, kSegGlassStyle,
                          I::GlassStyle, style_desc, nullptr);
        }
        {
            const I rates[] = {I::GlassStatic, I::Glass30, I::Glass60, I::GlassRateAuto};
            const int hits[] = {kGlassRateHit, kGlassRateHit + 1, kGlassRateHit + 2, kGlassRateHit + 3};
            const int active = g.rate == 0 ? 0 : g.rate == 30 ? 1 : g.rate == 60 ? 2 : 3;
            segmented_row(lay.glass_rate, lay.glass_rates, 4, rates, active, H::SettingsToggle, hits, kSegGlassRate,
                          I::GlassRate, l10n::Get(I::GlassRateDesc), nullptr);
        }
        const I titles[] = {I::GlassOpacity, I::GlassThickness, I::GlassIor, I::GlassDispersion, I::GlassGlare, I::GlassAngle, I::GlassFrost};
        const wchar_t* units[] = {L"%", L" DIP", L"", L"", L"%", L"\x00B0", L"%"};
        for (int k = 0; k < 7; ++k) {
            if (!shown(lay.glass_slider[k])) continue;
            wchar_t ior[12]{};
            if (k == 2) swprintf_s(ior, L"%.2f", g.ior);
            slider(lay.glass_slider[k], lay.glass_cells[k], GlassSliderValue(g, k), kGlassSliderMax[k], nullptr, nullptr,
                   H::SettingsToggle, titles[k], l10n::Get(k ? I::GlassTuneDesc : I::GlassOpacityDesc), units[k], nullptr,
                   kGlassSliderMin[k], k == 2 ? ior : nullptr, 65.0f, kGlassSliderHit + k);
        }
        const I flags[] = {I::GlassMenus, I::GlassPointer, I::GlassBattery, I::GlassSync};
        const I descs[] = {I::GlassMenusDesc, I::GlassPointerDesc, I::GlassBatteryDesc, I::GlassSyncDesc};
        const bool checked[] = {g.menus, g.pointer, g.battery};
        for (int i = 0; i < 3; ++i) toggle(lay.glass_switches[i], flags[i], descs[i], nullptr, checked[i], kGlassToggleHit + i);
        if (shown(lay.glass_switches[3])) {
            // 与桌面整理同步: not available yet, shown on a neutral switch.
            const auto& r = lay.glass_switches[3];
            const float cy = r.top + kSettingsRowDip * 0.5f * s;
            row_text(r, l10n::Get(flags[3]), l10n::Get(descs[3]), nullptr, r.right - 74 * s);
            fluent::ControlState unavailable{};
            unavailable.enabled = false;
            painter_.DrawSwitch(D2D1::RectF(r.right - 60 * s, cy - 16 * s, r.right - 16 * s, cy + 16 * s), L"", unavailable);
        }
        disclosure(lay.glass_advanced, I::GlassAdvanced, I::GlassTuneDesc, kGlassAdvancedBit);
    }
    toggle(lay.menu_acrylic_row, I::MenuAcrylic, I::MenuAcrylicDesc, L"\xE700", vm.settings_menu_acrylic, 36);

    // ==== 背景与透明度 ===========================================================
    if (shown(lay.wallpaper_card)) {
        const auto& r = lay.wallpaper_card;
        const auto& preview = lay.wallpaper_preview;
        const float radius = 8 * s;
        painter_.FillRoundedRect(preview, radius, theme.fill_hover);
        bool drawn = false;
        if (!vm.background_image.empty()) {
            ComPtr<ID2D1Factory> factory;
            dc->GetFactory(&factory);
            ComPtr<ID2D1RoundedRectangleGeometry> clip;
            if (factory.get()) factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(preview, radius, radius), &clip);
            if (clip.get()) dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clip.get()), nullptr);
            drawn = material_.DrawSourceCover(dc, preview, vm.background_image);
            if (clip.get()) dc->PopLayer();
        }
        if (!drawn) {
            painter_.DrawGlyph(L"\xEB9F", D2D1::RectF((preview.left + preview.right) * 0.5f - 8 * s, (preview.top + preview.bottom) * 0.5f - 8 * s,
                                                     (preview.left + preview.right) * 0.5f + 8 * s, (preview.top + preview.bottom) * 0.5f + 8 * s),
                               theme.text_secondary);
        }
        painter_.StrokeRoundedRect(preview, radius, theme.stroke_card);
        const auto title_band = D2D1::RectF(r.left, preview.top + 20 * s - kSettingsRowDip * 0.5f * s, r.right, r.bottom);
        row_text(title_band, l10n::Get(I::SettingsWallpaper),
                 vm.background_image.empty() ? l10n::Get(I::SettingsWallpaperDesc) : FileNameOf(vm.background_image), nullptr,
                 text_edge(r, lay.wallpaper_choose), preview.right + 14 * s);
        fluent::ControlState choose{};
        choose.hovered = IsHovered(vm, H::SettingsWallpaper, 0);
        choose.pressed = choose.hovered && vm.button_pressed;
        painter_.DrawButton({lay.wallpaper_choose, l10n::Get(I::ChooseImage), {}, fluent::ButtonKind::Standard, choose});
        fluent::ControlState clear{};
        clear.enabled = !vm.background_image.empty();
        clear.hovered = clear.enabled && IsHovered(vm, H::SettingsWallpaper, 1);
        clear.pressed = clear.hovered && vm.button_pressed;
        painter_.DrawButton({lay.wallpaper_clear, l10n::Get(I::Clear), {}, fluent::ButtonKind::Standard, clear});
    }
    {
        const I blurs[] = {I::WallpaperBlurOff, I::WallpaperBlurLight, I::WallpaperBlurStrong};
        const int blur_ticks[] = {0, 14, 28};
        const bool dim = dim_begin(vm.background_image.empty());
        slider(lay.wallpaper_blur_card, lay.wallpaper_blur_row, vm.wallpaper_blur, kWallpaperBlurMax, blur_ticks, blurs,
               H::SettingsWallpaperBlur, I::SettingsWallpaperBlur, l10n::Get(I::SettingsWallpaperBlurDesc), L" px", nullptr);
        dim_end(dim);
        const I looks[] = {I::WallpaperLookSubtle, I::WallpaperLookBalanced, I::WallpaperLookVivid};
        const int look_ticks[] = {25, 50, 75};
        slider(lay.wallpaper_look_card, lay.wallpaper_look_row, vm.wallpaper_look, kPanelTransparencyMax, look_ticks, looks,
               H::SettingsWallpaperLook, I::SettingsWallpaperLook, l10n::Get(I::SettingsWallpaperLookDesc), L"%", L"\xE7A1");
    }

    // ==== 文字与语言 =============================================================
    {
        const I languages[] = {I::LanguageSystem, I::LanguageZhCN, I::LanguageZhTW, I::LanguageEnUS};
        dropdown(lay.language_card, lay.language_choice, I::SettingsLanguage, I::SettingsLanguageDesc,
                 l10n::Get(languages[std::clamp(vm.settings_language, 0, 3)]), 1, L"\xE775");
        const I render[] = {I::TextRenderAuto, I::TextRenderSharp, I::TextRenderSmooth};
        const int render_hits[] = {0, 1, 2};
        segmented_row(lay.text_render_card, lay.text_render_row, 3, render, std::clamp(vm.settings_text_render, 0, 2),
                      H::SettingsTextRender, render_hits, kSegTextRender, I::SettingsTextRender,
                      l10n::Get(I::SettingsTextRenderDesc), L"\xE8D2");
        const I sizes[] = {I::UiFontSmall, I::UiFontDefault, I::UiFontLarge, I::UiFontLarger};
        const int size_values[] = {90, 100, 112, 125};
        const int size_hits[] = {0, 1, 2, 3};
        int size_active = -1;
        for (int i = 0; i < 4; ++i) if (vm.settings_ui_font_scale == size_values[i]) size_active = i;
        segmented_row(lay.ui_font_size_card, lay.ui_font_size_row, 4, sizes, size_active, H::SettingsUiFontSize, size_hits,
                      kSegFontSize, I::SettingsUiFontSize, l10n::Get(I::SettingsUiFontSizeDesc), L"\xE8E9");
    }
}

}  // namespace pulse::ui
