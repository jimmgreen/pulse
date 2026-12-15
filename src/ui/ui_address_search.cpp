#include "ui_renderer.h"
#include "ui_renderer_internal.h"
#include "address_search_control.h"
#include "window_glass_theme.h"
#include "../app/keymap.h"

namespace pulse::ui {

D2D1_COLOR_F MainRenderer::HostedEditInk(D2D1_RECT_F bounds, bool dark, D2D1_COLOR_F fallback, bool address) {
    if (!glass_backdrop_active_) return fallback;
    if (address && toolbar_glass_zones_cache_ && toolbar_glass_zones_cache_->address_edit_ink.a > 0.f)
        return toolbar_glass_zones_cache_->address_edit_ink;
    const auto sample = glass_luma_grid_.SampleZonePx(bounds, frame_rect_, dark, -1);
    return MakeGlassZoneTheme(glass_base_theme_, sample, true, GlassZoneRole::Chrome).text;
}

D2D1_RECT_F MainRenderer::AddressSearchButtonRect(float w) const {
    const auto field = SearchBarRect(w);
    const float width = (field.right - field.left) / scale_ - 8.0f;
    return D2D1::RectF(field.right - (width + 4.0f) * scale_, field.top + 3.0f * scale_,
                      field.right - 4.0f * scale_, field.bottom - 3.0f * scale_);
}

AddressSearchLayout MainRenderer::AddressSearchLayoutFor(D2D1_RECT_F field) const {
    if (!EmbeddedPickerLayout()) return LayoutAddressSearch(field, scale_);
    // One slot fits both the Esc keycap (empty box) and the clear button (typed text),
    // so the hosted edit keeps its width while typing.
    const float keycap = painter_.MeasureBadgeWidth(l10n::Get(l10n::StringId::PickerSearchEscBack));
    return LayoutPickerAddressSearch(field, scale_, (std::max)(24.0f * scale_, keycap));
}

void MainRenderer::DrawAddressSearchChrome(const WindowViewModel& vm, float w, const Theme& theme) {
    if (search_hidden_) return;
    const auto field = SearchBarRect(w);
    const auto toolbar = ToolbarLayoutAt(w, 0);
    if (EmbeddedPickerLayout() && !vm.address_searching) {
        const float width = field.right - field.left;
        if (width < 24.0f * scale_) return;
        const bool hover = IsHovered(vm, HitTestResult::AddressSearch);
        const bool filtered = !vm.address_search_text.empty();
        const auto ink = filtered ? theme.accent : hover ? theme.text : theme.text_secondary;
        const float center = (field.top + field.bottom) * 0.5f;
        const float inset = 3.0f * scale_;
        const auto button = D2D1::RectF(field.left, field.top + inset, field.right - inset, field.bottom - inset);
        if (hover) painter_.FillRoundedRect(button, theme.radius_control * scale_, theme.fill_hover);
        const float icon = (std::min)(button.right - button.left, 30.0f * scale_);
        DrawIconText(button.left, button.top, icon, button.bottom - button.top, kIconSearch, L"", ink, 0.85f);
        if (width < 60.0f * scale_) return;
        const auto& label = filtered ? vm.address_search_text : vm.address_search_placeholder;
        const float left = button.left + icon;
        float right = button.right - 6.0f * scale_;
        const float key = painter_.MeasureBadgeWidth(L"Ctrl+K");
        if (right - left >= key + 90.0f * scale_) {
            painter_.DrawBadge({D2D1::RectF(right - key, center - 9.0f * scale_, right, center + 9.0f * scale_),
                                L"Ctrl+K", glass::BadgeKind::Keycap});
            right -= key + 6.0f * scale_;
        }
        MakeBrush(compositor_->Dc(), ink, brTextSecondary_);
        DrawTextEndEllipsis(compositor_, compositor_->SmallFormat(), brTextSecondary_.get(), label,
                            left, field.top, right - left, field.bottom - field.top);
        return;
    }
    if (!vm.address_searching && toolbar.merged_search) {
        const auto button=D2D1::RectF(field.right-32*scale_,field.top,field.right,field.bottom);
        if (glass_style_.Active()) {
            const float d = (std::min)(button.right - button.left, button.bottom - button.top);
            const float cx = (button.left + button.right) * 0.5f, cy = (button.top + button.bottom) * 0.5f;
            const auto disc = D2D1::RectF(cx - d * 0.5f, cy - d * 0.5f, cx + d * 0.5f, cy + d * 0.5f);
            if (IsHovered(vm, HitTestResult::AddressSearch))
                glass_style_.Widget(GlassWidget::Quiet, disc, {.hovered = true});
            DrawIconText(disc.left, disc.top, d, d, kIconSearch, L"", theme.text_secondary, 0.85f);
            return;
        }
        DrawButton(button,theme,IsHovered(vm,HitTestResult::AddressSearch) ? theme.fill_hover : kTransparent,
            kIconSearch,L"",theme.text_secondary,true,true);
        return;
    }
    glass::ControlState state{};
    state.focused = vm.address_searching;
    state.hovered = IsHovered(vm, HitTestResult::AddressSearch);
    const D2D1_COLOR_F saved_text_bg = text_background_;
    if (painter_.GlassMode()) {
        const D2D1_COLOR_F field_fill = state.focused ? theme.fill_input_focus
            : state.hovered ? theme.fill_input_hover : theme.fill_input;
        text_background_ = BlendOver(field_fill, theme.bg);
    }
    if (vm.address_searching) {
        const auto layout = AddressSearchLayoutFor(field);
        // The picker's box: Esc keycap while empty, the clear button once text is typed.
        const bool picker_box = EmbeddedPickerLayout();
        auto drawn = layout;
        if (picker_box) drawn.close.left = vm.address_search_has_text
            ? (std::max)(drawn.close.left, drawn.close.right - 24.0f * scale_) : drawn.close.right;
        AddressSearchControlState control;
        control.clear_glass = !picker_box && painter_.GlassMode();
        control.search_capsule = !picker_box && glass_style_.Active();
        control.focused = vm.address_searching;
        control.current = vm.address_search_current; control.content = vm.address_search_content;
        control.scope_label = vm.address_search_scope_label; control.scope_animation = vm.address_scope_animation;
        if (IsHovered(vm, HitTestResult::AddressSearchScope)) control.hover = AddressSearchPart::Scope;
        else if (IsHovered(vm, HitTestResult::AddressSearchMode)) control.hover = AddressSearchPart::Mode;
        else if (IsHovered(vm, HitTestResult::AddressSearchOptions)) control.hover = AddressSearchPart::Options;
        else if (IsHovered(vm, HitTestResult::AddressSearchClear) || IsHovered(vm, HitTestResult::AddressSearchClose)) control.hover = AddressSearchPart::Close;
        else if (state.hovered) control.hover = AddressSearchPart::Field;
        DrawAddressSearchControl(painter_, compositor_->Dc(), theme, field, drawn, scale_, control,
            [&](float x, float y, float width, float height, const wchar_t* glyph, D2D1_COLOR_F color, float ratio) {
                DrawIconText(x, y, width, height, glyph, L"", color, ratio);
            },
            [&](const std::wstring& text, D2D1_RECT_F bounds, D2D1_COLOR_F color) {
                MakeBrush(compositor_->Dc(), color, brText_);
                DrawGlassTextEndEllipsis(compositor_->SmallFormat(), brText_.get(), text,
                    bounds.left, bounds.top, std::max(0.0f, bounds.right - bounds.left), bounds.bottom - bounds.top);
            },
            [&](const std::wstring& text) { return MeasureTextWidth(compositor_->DwriteFactory(), compositor_->SmallFormat(), text); });
        if (picker_box && !vm.address_search_has_text && layout.close.right > layout.close.left) {
            const std::wstring& esc = l10n::Get(l10n::StringId::PickerSearchEscBack);
            const float cap = (std::min)(painter_.MeasureBadgeWidth(esc), layout.close.right - layout.close.left);
            painter_.DrawBadge({D2D1::RectF(layout.close.right - cap, layout.close.top, layout.close.right, layout.close.bottom),
                esc, glass::BadgeKind::Keycap});
        }
        if (!vm.address_editing) {
            const auto text = vm.address_search_text.empty()
                ? l10n::Get(vm.address_search_content ? l10n::StringId::SearchContentHint : l10n::StringId::SearchNameHint) : vm.address_search_text;
            ComPtr<ID2D1SolidColorBrush> brush;
            compositor_->Dc()->CreateSolidColorBrush(vm.address_search_text.empty()
                ? theme.text_secondary : theme.text, &brush);
            if (brush.get()) DrawTextRect(compositor_->Dc(), EmbeddedPickerLayout() ? compositor_->FileNameFormat() : compositor_->AddressFormat(), brush.get(),
                text, layout.input.left, layout.input.top, layout.input.right - layout.input.left,
                layout.input.bottom - layout.input.top);
        }


    } else {
        glass::TextFieldSpec search;
        search.bounds = field;
        search.state = state;
        search.placeholder = toolbar.navigation_tier == NavigationTier::Narrow || vm.address_search_placeholder.empty()
            ? l10n::Get(l10n::StringId::Search) : vm.address_search_placeholder;
        search.leading_glyph = L"\xE721";
        const auto& shortcuts = app::ActiveKeymap().Bindings(app::KeyAction::Search);
        const std::wstring keycap = field.right - field.left >= 220 * scale_ && !shortcuts.empty()
            ? app::ChordDisplay(shortcuts.front()) : std::wstring{};
        search.trailing_keycap = keycap;
        search.suppress_text = true;
        // Liquid glass: the same raised capsule as quick search, not the inset field.
        search.share_glass_surface = glass_style_.Active() && !EmbeddedPickerLayout() &&
            glass_style_.Widget(GlassWidget::Button, field, {.hovered = state.hovered});
        painter_.DrawTextField(search);
        MakeBrush(compositor_->Dc(),theme.text_secondary,brTextSecondary_);
        const float text_left=field.left+36*scale_;
        const float text_right=field.right-14*scale_-painter_.MeasureBadgeWidth(search.trailing_keycap);
        DrawGlassTextEndEllipsis(EmbeddedPickerLayout() ? compositor_->FileNameFormat() : compositor_->TextFormat(),
            brTextSecondary_.get(),std::wstring(search.placeholder),text_left,field.top,
            std::max(0.0f,text_right-text_left),field.bottom-field.top);
    }
    // The accent underline that grows in on entering search is the Fluent cue;
    // on liquid glass focus is the field's own bright rim, with no line under it.
    if (vm.address_search_animation > 0.0f && !painter_.GlassMode()) {
        auto color = theme.accent;
        color.a *= vm.address_search_animation;
        ComPtr<ID2D1SolidColorBrush> brush;
        compositor_->Dc()->CreateSolidColorBrush(color, &brush);
        const float right = field.right - 6.0f * scale_;
        const float width = (field.right - field.left - 12.0f * scale_) * vm.address_search_animation;
        if (brush.get()) compositor_->Dc()->DrawLine(D2D1::Point2F(right - width, field.bottom - scale_),
            D2D1::Point2F(right, field.bottom - scale_), brush.get(), 2.0f * scale_);
    }
    text_background_ = saved_text_bg;
}

} // namespace pulse::ui
