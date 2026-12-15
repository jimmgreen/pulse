#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>
#include <dwrite.h>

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
    struct Line { float top, bottom, dx; };
    std::wstring alignment;
    std::vector<Line> lines;

    void Paragraphs(std::wstring_view source) {
        if (source.size() < 3 || source.size() > 511 || !(source.size() & 1)) return;
        for (size_t i = 0; i < source.size(); ++i) {
            if (i & 1) { if (source[i] != L',') return; }
            else if (source[i] < L'0' || source[i] > L'4') return;
        }
        for (size_t i = 0; i < source.size(); i += 2) alignment += source[i];
    }

    // Keep one DirectWrite layout for search and selection. Soft-wrapped
    // lines retain their paragraph alignment until a real newline.
    void AlignLines(IDWriteTextLayout* layout, float available) {
        lines.clear();
        if (alignment.empty() || !layout) return;
        UINT32 count = 0;
        layout->GetLineMetrics(nullptr, 0, &count);
        if (count <= 1 || count > 512) return;
        layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        std::vector<DWRITE_LINE_METRICS> metrics(count);
        if (FAILED(layout->GetLineMetrics(metrics.data(), count, &count))) return;
        UINT32 start = 0;
        size_t paragraph = 0;
        float y = 0;
        for (const auto& m : metrics) {
            const auto code = paragraph < alignment.size() ? alignment[paragraph] : alignment.front();
            const UINT32 trailing = (std::max)(m.trailingWhitespaceLength, m.newlineLength);
            float dx = 0;
            if ((code == L'1' || code == L'2') && m.length > trailing) {
                DWRITE_HIT_TEST_METRICS hit{};
                float line_right = 0, line_top = 0;
                if (SUCCEEDED(layout->HitTestTextPosition(start + m.length - trailing - 1, TRUE,
                                                         &line_right, &line_top, &hit)))
                    dx = (std::max)(0.f, available - line_right) * (code == L'1' ? .5f : 1.f);
            }
            if (!lines.empty() && lines.back().dx == dx) lines.back().bottom += m.height;
            else lines.push_back({y, y + m.height, dx});
            y += m.height;
            start += m.length;
            if (m.newlineLength) ++paragraph;
        }
    }

    float LineX(float y) const {
        for (const auto& line : lines) if (y < line.bottom) return line.dx;
        return lines.empty() ? 0.f : lines.back().dx;
    }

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
