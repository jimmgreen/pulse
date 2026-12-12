#pragma once

#include <algorithm>
#include <string>

namespace pulse::ui::word {

struct Frame {
    enum class Wrap { Block, Left, Right, Either, Behind };
    Wrap wrap = Wrap::Block;
    int left = 0, top = 0, right = 0, bottom = 0;
    int pad_left = 0, pad_top = 0, pad_right = 0, pad_bottom = 0;
    int pct_width = 0, pct_height = 0, stroke_width = 0;
    bool page_width = false, page_height = false;
    float vertical = 0;
    std::wstring fill, stroke, kind;
    float x = 0, width = 0, inset = 0;

    float Width(float body, float scale, int page, int absolute) const {
        const float ref = page_width && page > 0 ? page * scale / 15.f : body;
        const float extent = pct_width ? ref * (pct_width / 100000.f) : absolute * scale / 9525.f;
        return extent > 0 ? (std::min)(body, extent) : body;
    }
    float Height(float body, float scale, int page, int absolute) const {
        const float ref = page_height && page > 0 ? page * scale / 15.f : body;
        return (std::min)(body, pct_height ? ref * (pct_height / 100000.f) : absolute * scale / 9525.f);
    }

    // Keep both text insets proportional if the preview pane is narrower than the shape.
    float ContentWidth(float available, float scale) {
        width = available;
        const float pads = (std::min)(width * .8f, (pad_left + pad_right) * scale / 9525.f);
        inset = pads > 0 ? pads * pad_left / (pad_left + pad_right) : 0;
        return (std::max)(1.f, width - pads);
    }
};

// DirectWrite shapes a paragraph at one width. Pick the permitted side with
// more space, falling back below the object in a narrow pane.
struct Flow {
    float x = 0, width = 0, bottom = 0;

    bool Begin(const Frame& frame, float margin, float body, float scale, float end) {
        using Wrap = Frame::Wrap;
        if (frame.wrap == Wrap::Block) return false;
        x = margin;
        width = body;
        if (frame.wrap != Wrap::Behind) {
            const float right = frame.x + frame.width + frame.right * scale / 9525.f;
            const float before = frame.x - margin - frame.left * scale / 9525.f;
            const float after = margin + body - right;
            if (frame.wrap == Wrap::Left || (frame.wrap == Wrap::Either && before >= after)) {
                width = before;
            } else {
                x = right;
                width = after;
            }
            if (width < (std::max)(104.f * scale, body * .24f)) return false;
        }
        bottom = end + frame.bottom * scale / 9525.f;
        return true;
    }
};

} // namespace pulse::ui::word
