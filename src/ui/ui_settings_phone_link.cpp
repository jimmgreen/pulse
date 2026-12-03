#include "ui_renderer.h"

#ifdef PULSE_WITH_PHONE_LINK

#include "ui_renderer_internal.h"

namespace pulse::ui {

void MainRenderer::DrawPhoneLinkSettings(const WindowViewModel& vm, const SettingsLayout& lay, const Theme& theme) {
    using Kind = PhoneLinkRowView::Kind;
    auto* dc = compositor_->Dc();
    const auto hovered = [&](PhoneLinkAction action, int transfer) {
        return IsHovered(vm, HitTestResult::PhoneLinkSettings, static_cast<int>(action)) &&
               vm.hover_sub_index == transfer;
    };
    const auto& view = vm.settings_phone_link;
    for (size_t i = 0; i < lay.phone_link.sections.size(); ++i) {
        const auto& section = view.sections[i];
        const auto& group = lay.phone_link.sections[i];
        if (!section.title.empty() && VisibleInContent(group.heading, lay.content)) {
            painter_.DrawWrappedSection(section.title, D2D1::Point2F(group.heading.left, group.heading.top + 3.0f * scale_),
                                        group.heading.right - group.heading.left, theme.text);
        }
        for (size_t j = 0; j < group.rows.size(); ++j) {
            const auto& place = group.rows[j];
            if (!VisibleInContent(place.card, lay.content)) continue;
            const auto& row = section.rows[j];
            const bool hot = (row.kind == Kind::Switch && row.enabled && hovered(row.toggle, -1)) ||
                             (row.kind == Kind::Transfer && hovered(PhoneLinkAction::SelectTransfer, row.transfer));
            const auto card = D2D1::RoundedRect(place.card, 8.0f * scale_, 8.0f * scale_);
            MakeBrush(dc, hot ? theme.fill_hover : theme.fill_input, brFillInput_);
            MakeBrush(dc, row.kind == Kind::Transfer && row.checked ? theme.accent : theme.stroke_card, brStrokeCard_);
            dc->FillRoundedRectangle(card, brFillInput_.get());
            dc->DrawRoundedRectangle(card, brStrokeCard_.get());
            if (!row.title.empty()) {
                painter_.DrawText(row.title, place.title, compositor_->TextFormat(),
                                  row.enabled ? theme.text : theme.text_secondary);
            }
            if (!row.detail.empty()) {
                painter_.DrawWrappedCaption(row.detail, D2D1::Point2F(place.detail.left, place.detail.top),
                                            place.detail.right - place.detail.left, theme.text_secondary);
            }
            if (row.kind == Kind::Switch) {
                fluent::ControlState state;
                state.enabled = row.enabled;
                state.checked = row.checked;
                state.hovered = hot;
                painter_.DrawSwitch(place.control, L"", state);
            } else if (row.kind == Kind::Text) {
                fluent::TextFieldSpec field;
                field.bounds = place.control;
                field.hosted_edit = true;
                painter_.DrawTextField(field);
            } else if (row.kind == Kind::Qr && view.qr && !view.qr->empty()) {
                const auto& matrix = *view.qr;
                const int count = static_cast<int>(matrix.size());
                const float unit = std::floor((place.control.right - place.control.left) / static_cast<float>(count + 8));
                if (unit >= 1.0f) {
                    const float left = std::round(place.control.left);
                    const float top = std::round(place.control.top);
                    const float extent = static_cast<float>(count + 8) * unit;
                    MakeBrush(dc, D2D1::ColorF(D2D1::ColorF::White), brFillHover_);
                    dc->FillRectangle(D2D1::RectF(left, top, left + extent, top + extent), brFillHover_.get());
                    MakeBrush(dc, D2D1::ColorF(D2D1::ColorF::Black), brFillHover_);
                    for (size_t r = 0; r < matrix.size(); ++r) {
                        const float y = top + static_cast<float>(r + 4) * unit;
                        for (size_t c = 0; c < matrix[r].size(); ++c) {
                            if (matrix[r][c] != '1') continue;
                            const float x = left + static_cast<float>(c + 4) * unit;
                            dc->FillRectangle(D2D1::RectF(x, y, x + unit, y + unit), brFillHover_.get());
                        }
                    }
                }
            }
            for (size_t k = 0; k < place.buttons.size(); ++k) {
                const auto& item = row.buttons[k];
                fluent::ControlState state;
                state.enabled = item.enabled;
                state.hovered = item.enabled && hovered(item.action, row.transfer);
                painter_.DrawButton({place.buttons[k], item.label, {}, fluent::ButtonKind::Standard, state});
            }
        }
    }
}

float MainRenderer::PhoneLinkTransferOffset(const WindowViewModel& vm, int transfer,
                                            float width, float height) const {
    const auto lay = MakeSettingsLayout(vm, D2D1::RectF(0, 0, width, height), scale_,
                                         title_bar_height_, status_height_, &painter_);
    for (size_t i = 0; i < lay.phone_link.sections.size(); ++i) {
        const auto& group = lay.phone_link.sections[i];
        for (size_t j = 0; j < group.rows.size(); ++j) {
            if (vm.settings_phone_link.sections[i].rows[j].transfer == transfer)
                return (std::max)(0.0f, group.rows[j].card.top - lay.content_origin - 12.0f * scale_);
        }
    }
    return vm.settings_scroll;
}

D2D1_RECT_F MainRenderer::PhoneLinkTextBounds(const WindowViewModel& vm, float width, float height,
                                              D2D1_RECT_F& viewport) const {
    const auto lay = MakeSettingsLayout(vm, D2D1::RectF(0, 0, width, height), scale_,
                                         title_bar_height_, status_height_, &painter_);
    viewport = lay.content;
    return lay.phone_link.text;
}

} // namespace pulse::ui

#endif
