// settings_appearance_layout.h — 外观 (settings page 0), rebuilt as the first page
// of the settings redesign (pulse-settings-redesign.html).
//
// One centred column (at most 760 DIP) of glass sheets, one sheet per section.
// Every row is the same three parts: a 32 DIP icon tile, the title over a
// one-line description, and ONE trailing control (segments, a switch, a
// dropdown, a slider or swatches). Dependent options are inset sub-rows of the
// row they depend on; nothing is paired side by side. When a control does not
// fit beside its text the row grows and the control moves under the text.
//
// The rectangles are the same SettingsLayout fields the hit test, the
// controller and the flow tests already use; DrawSettingsAppearance
// (ui_settings_appearance.cpp) reads the same rows back.
//
// Included inside ui_renderer_internal.h's anonymous namespace, through
// settings_layout_sections.h.

inline constexpr float kSettingsColumnMaxDip = 760.0f;   // the content column of a redesigned page
inline constexpr float kSettingsRowDip = 64.0f;          // a row's text band; controls centre on it
inline constexpr float kSettingsRowTextDip = 62.0f;      // 16 padding + 32 icon tile + 14 gap
inline constexpr float kSettingsSubInsetDip = 28.0f;     // dependent sub-rows
inline constexpr float kSettingsControlDip = 32.0f;      // segments, dropdowns, buttons

// 主题色: the first swatch follows Windows (bloom dot 0); the others are bloom
// dots, so the existing SettingsAccent press/release path applies them.
inline constexpr int kAccentSwatchDot[kAccentSwatchCount] = {0, 7, 9, 10, 11, 12, 13, 15, 16, 18};

struct SettingsColumn { float left = 0.0f, right = 0.0f; };
inline SettingsColumn SettingsPageColumn(const SettingsLayout& l, float scale) {
    const float width = l.content.right - l.content.left;
    const float column = (std::max)(0.0f, (std::min)(width - 40.0f * scale, kSettingsColumnMaxDip * scale));
    const float left = std::floor(l.content.left + (width - column) * 0.5f);
    return {left, left + column};
}

// Rows of one redesigned page, stacked into the current section's sheet.
struct SettingsRows {
    SettingsLayout& l;
    float scale;
    float left, right;
    float& y;
    const glass::Painter* painter;
    int group = -1;
    float group_top = 0.0f;
    bool has_row = false, previous_sub = false;
    float band_top = -1.0f;

    float TextLeft() const { return left + kSettingsRowTextDip * scale; }
    float End(const D2D1_RECT_F& r) const { return r.right - 16.0f * scale; }

    void CloseBand() {
        if (band_top >= 0.0f) l.child_bands.push_back(D2D1::RectF(left, band_top, right, y));
        band_top = -1.0f;
    }
    void EndSection() {
        CloseBand();
        if (group >= 0 && has_row) l.group[group] = D2D1::RectF(left, group_top, right, y);
        has_row = previous_sub = false;
    }
    // A small title above the section's sheet.
    void Section(l10n::StringId title) {
        EndSection();
        if (l.section_count >= 8) return;
        y += (l.section_count == 0 ? 18.0f : 28.0f) * scale;
        group = l.section_count++;
        l.section_title[group] = title;
        l.section[group] = D2D1::RectF(left, y, right, y + 30.0f * scale);
        y += 34.0f * scale;
        group_top = y;
    }
    // A row of the sheet: hairline above it unless it opens the sheet; a sub-row is
    // inset, sits on the sheet's dependent band and is separated from its parent only
    // by that band.
    D2D1_RECT_F Row(float h = kSettingsRowDip, bool sub = false) {
        if (has_row) {
            if (sub && previous_sub) l.dividers.push_back(D2D1::RectF(left + (kSettingsSubInsetDip + 34.0f) * scale, y, right - 16.0f * scale, y));
            else if (!sub) { CloseBand(); l.dividers.push_back(D2D1::RectF(left + 16.0f * scale, y, right - 16.0f * scale, y)); }
        }
        if (sub && band_top < 0.0f) band_top = y;
        if (!sub && group >= 0) ++l.section_rows[group];
        has_row = true; previous_sub = sub;
        const auto r = D2D1::RectF(sub ? left + kSettingsSubInsetDip * scale : left, y, right, y + h * scale);
        y = r.bottom;
        return r;
    }
    // The trailing control of the row just added (w px wide, 32 DIP tall), centred on
    // the text band; below the text when the text would keep less than min_text DIP.
    D2D1_RECT_F Trail(D2D1_RECT_F& r, float w, float min_text = 180.0f) {
        const float end = End(r);
        const float cy = r.top + kSettingsRowDip * 0.5f * scale;
        if (end - w >= TextLeft() + min_text * scale) {
            const float h = kSettingsControlDip * 0.5f * scale;
            return D2D1::RectF(end - w, cy - h, end, cy + h);
        }
        r.bottom += 40.0f * scale;
        y = r.bottom;
        return D2D1::RectF(TextLeft(), r.bottom - 44.0f * scale, (std::min)(end, TextLeft() + w), r.bottom - 12.0f * scale);
    }
    float Measure(l10n::StringId id, float fallback) const {
        return painter ? painter->MeasureButtonWidth(l10n::Get(id)) : fallback * scale;
    }
    // Equal segments sized by the longest label.
    void Segments(D2D1_RECT_F& r, D2D1_RECT_F* out, std::initializer_list<l10n::StringId> labels, float min_text = 180.0f) {
        float each = 56.0f * scale;
        for (const auto id : labels) each = (std::max)(each, Measure(id, 13.0f * static_cast<float>(l10n::Get(id).size()) + 28.0f) + 4.0f * scale);
        const int count = static_cast<int>(labels.size());
        const auto c = Trail(r, each * static_cast<float>(count), min_text);
        const float w = (c.right - c.left) / static_cast<float>(count);
        for (int i = 0; i < count; ++i) out[i] = D2D1::RectF(c.left + w * i, c.top, c.left + w * (i + 1), c.bottom);
    }
    // A slider in the three cells SettingsSlider reads (track, then its value at the right).
    void Slider(D2D1_RECT_F& r, D2D1_RECT_F* cells, float w_dip) {
        auto c = Trail(r, w_dip * scale, 150.0f);
        c.top += 1.0f * scale; c.bottom += 1.0f * scale;   // the track sits 5 DIP over the cells' middle
        const float w = (c.right - c.left) / 3.0f;
        for (int i = 0; i < 3; ++i) cells[i] = D2D1::RectF(c.left + w * i, c.top, c.left + w * (i + 1), c.bottom);
    }
};

float LayoutSettingsAppearance(SettingsLayout& l, const WindowViewModel& vm, float scale,
                               float y, const glass::Painter* painter) {
    using I = l10n::StringId;
    const auto column = SettingsPageColumn(l, scale);
    const bool glass = painter && painter->GlassWorkspace();
    // The page title and lead line share the column.
    l.page_heading.left = column.left;
    l.page_heading.right = column.right;
    l.section_side = false;
    SettingsRows rows{l, scale, column.left, column.right, y, painter};
    const float text_left = rows.TextLeft();

    // ---- 主题与颜色 --------------------------------------------------------
    rows.Section(I::SettingsSecThemeColor);
    l.theme_row = rows.Row();
    rows.Segments(l.theme_row, l.theme_tile, {I::SettingsThemeLight, I::SettingsThemeDark, I::SettingsThemeSystem});

    l.accent_card = rows.Row();
    l.accent_picker = {};
    {
        const bool open = (vm.settings_expanded & 32u) != 0;
        // The custom well: liquid glass draws 自定义 left of a separate adjust key
        // (AccentButtons: the well is the bounds moved left by their height + 8).
        const float bw = rows.Measure(open && !glass ? I::AccentCustomDone : I::AccentCustom, 72.0f) + (glass ? 28.0f : 22.0f) * scale;
        const float custom_w = glass ? bw + (kSettingsControlDip + 8.0f) * scale : bw;
        float pitch = 30.0f * scale;
        const float gap = 14.0f * scale;
        const float swatches_w = pitch * kAccentSwatchCount - 8.0f * scale;
        const auto c = rows.Trail(l.accent_card, swatches_w + gap + custom_w, 150.0f);
        const float room = c.right - c.left - gap - custom_w + 8.0f * scale;
        if (room < pitch * kAccentSwatchCount) pitch = (std::max)(26.0f * scale, room / kAccentSwatchCount);
        const float cy = (c.top + c.bottom) * 0.5f;
        const float d = (std::min)(22.0f * scale, pitch - 6.0f * scale);
        for (int k = 0; k < kAccentSwatchCount; ++k) {
            const float x = c.left + pitch * k;
            l.accent_swatch[k] = D2D1::RectF(x, cy - d * 0.5f, x + d, cy + d * 0.5f);
        }
        l.accent_custom_button = D2D1::RectF(c.right - bw, c.top, c.right, c.bottom);
        if (open) {
            l.accent_custom_head = rows.Row(kSettingsRowDip, true);
            const auto chip = rows.Trail(l.accent_custom_head, 120.0f * scale, 150.0f);
            l.accent_custom_swatch = chip;
            for (int i = 0; i < 3; ++i) {
                l.accent_slider_row[i] = rows.Row(kSettingsRowDip, true);
                rows.Slider(l.accent_slider_row[i], l.accent_slider_cells[i], 340.0f);
            }
        }
    }
    l.theme_pack_card = rows.Row();
    l.theme_pack_choice = rows.Trail(l.theme_pack_card, 176.0f * scale);
    l.icon_theme_card = rows.Row();
    l.icon_theme_choice = rows.Trail(l.icon_theme_card, 176.0f * scale);

    // ---- 材质 ---------------------------------------------------------------
    rows.Section(I::ThemeFlyMaterial);
    {
        // The window effects as a gallery under the row's text: five small tiles
        // (fewer columns when the column is narrow). SettingsEffect hit regions.
        const float avail = column.right - 16.0f * scale - text_left;
        const float gap = 10.0f * scale;
        const int columns = avail >= 5 * 84.0f * scale + 4 * gap ? 5 : avail >= 3 * 84.0f * scale + 2 * gap ? 3 : 2;
        const int lines = (kWindowEffectCount + columns - 1) / columns;
        constexpr float kTileH = 78.0f, kPitch = 86.0f, kTop = 58.0f;
        l.effect_card = rows.Row(kTop + kPitch * lines + 6.0f);
        l.effect_choice = {};
        const float w = (avail - gap * (columns - 1)) / columns;
        for (int i = 0; i < kWindowEffectCount; ++i) {
            const float x = text_left + (i % columns) * (w + gap);
            const float top = l.effect_card.top + (kTop + (i / columns) * kPitch) * scale;
            l.effect_row[i] = D2D1::RectF(x, top, x + w, top + kTileH * scale);
        }
    }
    const bool frame_material = vm.window_effect != WindowEffect::None && vm.window_effect != WindowEffect::LiquidGlass;
    if (frame_material) {
        l.frame_look_card = rows.Row(kSettingsRowDip, true);
        rows.Slider(l.frame_look_card, l.frame_look_row, 300.0f);
    }
    if (vm.window_effect == WindowEffect::LiquidGlass) {
        l.glass_style = rows.Row(kSettingsRowDip, true);
        rows.Segments(l.glass_style, l.glass_preset, {I::GlassDrop, I::GlassClassic, I::GlassMist, I::GlassPrism}, 150.0f);
        l.glass_rate = rows.Row(kSettingsRowDip, true);
        rows.Segments(l.glass_rate, l.glass_rates, {I::GlassStatic, I::Glass30, I::Glass60, I::GlassRateAuto}, 150.0f);
        auto glass_slider = [&](int k) {
            l.glass_slider[k] = rows.Row(kSettingsRowDip, true);
            rows.Slider(l.glass_slider[k], l.glass_cells[k], 300.0f);
        };
        glass_slider(0);
        l.glass_switches[0] = rows.Row(kSettingsRowDip, true);
        // 更多玻璃选项: pointer highlight, battery, sync, then the optical parameters.
        l.glass_advanced = rows.Row(kSettingsRowDip, true);
        if (vm.settings_expanded & (1u << kGlassAdvancedBit)) {
            for (int i = 1; i < 4; ++i) l.glass_switches[i] = rows.Row(kSettingsRowDip, true);
            for (int k = 1; k < 7; ++k) glass_slider(k);
        }
    }
    l.menu_acrylic_row = rows.Row();

    // ---- 背景与透明度 -------------------------------------------------------
    rows.Section(I::SettingsSecBackground);
    l.wallpaper_card = rows.Row(72.0f);
    {
        // The wallpaper's own thumbnail takes the icon tile's place.
        const float cy = l.wallpaper_card.top + 36.0f * scale;
        l.wallpaper_preview = D2D1::RectF(column.left + 16.0f * scale, cy - 20.0f * scale, column.left + 80.0f * scale, cy + 20.0f * scale);
        const float cw = rows.Measure(I::Clear, 80.0f), bw = rows.Measure(I::ChooseImage, 120.0f);
        const float end = column.right - 16.0f * scale;
        const bool stacked = end - cw - bw - 8.0f * scale < l.wallpaper_preview.right + 14.0f * scale + 160.0f * scale;
        if (stacked) { l.wallpaper_card.bottom += 40.0f * scale; y = l.wallpaper_card.bottom; }
        const float top = stacked ? l.wallpaper_card.bottom - 44.0f * scale : cy - 16.0f * scale;
        l.wallpaper_clear = D2D1::RectF(end - cw, top, end, top + 32.0f * scale);
        l.wallpaper_choose = D2D1::RectF(l.wallpaper_clear.left - 8.0f * scale - bw, top, l.wallpaper_clear.left - 8.0f * scale, top + 32.0f * scale);
    }
    l.wallpaper_blur_card = rows.Row(kSettingsRowDip, true);
    rows.Slider(l.wallpaper_blur_card, l.wallpaper_blur_row, 300.0f);
    l.wallpaper_look_card = rows.Row();
    rows.Slider(l.wallpaper_look_card, l.wallpaper_look_row, 300.0f);

    // ---- 文字与语言 ---------------------------------------------------------
    rows.Section(I::SettingsSecTextLanguage);
    l.language_card = rows.Row();
    l.language_choice = rows.Trail(l.language_card, 176.0f * scale);
    l.text_render_card = rows.Row();
    rows.Segments(l.text_render_card, l.text_render_row, {I::TextRenderAuto, I::TextRenderSharp, I::TextRenderSmooth});
    l.ui_font_size_card = rows.Row();
    rows.Segments(l.ui_font_size_card, l.ui_font_size_row, {I::UiFontSmall, I::UiFontDefault, I::UiFontLarge, I::UiFontLarger});

    rows.EndSection();
    y += 14.0f * scale;
    l.footer = D2D1::RectF(column.left + 4.0f * scale, y, column.right, y + 28.0f * scale);
    y += 28.0f * scale + 16.0f * scale;
    return y;
}
