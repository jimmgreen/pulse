#include "phone_link_settings.h"

#ifdef PULSE_WITH_PHONE_LINK

#include "ui_view_model.h"
#include "ui_renderer_internal.h"

namespace pulse::ui {
namespace {

using Kind = PhoneLinkRowView::Kind;

HitTestResult ActionHit(PhoneLinkAction action, int transfer) {
    HitTestResult hit;
    hit.region = HitTestResult::PhoneLinkSettings;
    hit.index = static_cast<int>(action);
    hit.sub_index = transfer;
    return hit;
}

} // namespace

PhoneLinkSettingsLayout LayoutPhoneLinkSettings(const PhoneLinkSettingsView& view,
    float left, float right, float y, float scale, const PhoneLinkSettingsMetrics& metrics) {
    PhoneLinkSettingsLayout layout;
    layout.bottom = y;
    if (right - left < 84.0f * scale) return layout;

    const float inset = 16.0f * scale;
    const float gap = 8.0f * scale;
    const float inner_left = left + inset, inner_right = right - inset;
    for (const auto& section : view.sections) {
        PhoneLinkSectionLayout group;
        if (!section.title.empty()) {
            group.heading = D2D1::RectF(left, y, right, y + 24.0f * scale);
            y = group.heading.bottom + gap;
        }
        for (const auto& row : section.rows) {
            PhoneLinkRowLayout place;
            const float top = y;
            const float text_right = row.kind == Kind::Switch ? (std::max)(inner_left + scale, inner_right - 56.0f * scale) : inner_right;
            y += 12.0f * scale;
            if (!row.title.empty()) {
                place.title = D2D1::RectF(inner_left, y, text_right, y + 24.0f * scale);
                y = place.title.bottom;
            }
            if (!row.detail.empty()) {
                const float height = metrics.caption_height(row.detail, text_right - inner_left);
                place.detail = D2D1::RectF(inner_left, y, text_right, y + height);
                y = place.detail.bottom;
            }
            if (row.kind == Kind::Switch) {
                const float middle = (top + (std::max)(y + 12.0f * scale, top + 52.0f * scale)) / 2.0f;
                place.control = D2D1::RectF(inner_right - 42.0f * scale, middle - 16.0f * scale,
                                            inner_right, middle + 16.0f * scale);
            } else if (row.kind == Kind::Qr) {
                const float side = (std::min)(216.0f * scale, inner_right - inner_left);
                y += gap;
                place.control = D2D1::RectF(inner_left, y, inner_left + side, y + side);
                y = place.control.bottom;
            } else if (row.kind == Kind::Text) {
                y += gap;
                place.control = D2D1::RectF(inner_left, y, inner_right, y + 120.0f * scale);
                layout.text = place.control;
                y = place.control.bottom;
            }
            if (!row.buttons.empty()) {
                y += gap;
                float x = inner_left;
                const float height = 34.0f * scale;
                for (const auto& button : row.buttons) {
                    const float measured = metrics.button_width(button.label);
                    const float width = (std::min)(inner_right - inner_left, measured);
                    if (x > inner_left && x + width > inner_right) {
                        x = inner_left;
                        y += height + gap;
                    }
                    place.buttons.push_back(D2D1::RectF(x, y, x + width, y + height));
                    x += width + gap;
                }
                y += height;
            }
            y = (std::max)(y + 12.0f * scale, top + 52.0f * scale);
            place.card = D2D1::RectF(left, top, right, y);
            group.rows.push_back(std::move(place));
            y += gap;
        }
        layout.sections.push_back(std::move(group));
        y += gap;
    }
    layout.bottom = y;
    return layout;
}

HitTestResult HitPhoneLinkSettings(const PhoneLinkSettingsView& view,
    const PhoneLinkSettingsLayout& layout, float x, float y) {
    for (size_t i = 0; i < layout.sections.size(); ++i) {
        const auto& section = layout.sections[i];
        for (size_t j = 0; j < section.rows.size(); ++j) {
            const auto& place = section.rows[j];
            if (!ContainsPt(place.card, x, y)) continue;
            const auto& row = view.sections[i].rows[j];
            for (size_t k = 0; k < place.buttons.size(); ++k) {
                if (!ContainsPt(place.buttons[k], x, y)) continue;
                return row.buttons[k].enabled ? ActionHit(row.buttons[k].action, row.transfer) : HitTestResult{};
            }
            if (row.kind == Kind::Switch && row.enabled) return ActionHit(row.toggle, -1);
            if (row.kind == Kind::Transfer) return ActionHit(PhoneLinkAction::SelectTransfer, row.transfer);
            return {};
        }
    }
    return {};
}

} // namespace pulse::ui

#endif
