#pragma once

#include "word_floating.h"
#include "word_columns.h"
#include "word_picture.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace pulse::ui::word {

// Twips for page/paragraph dimensions, EMUs for drawing extents and offsets.
struct Paper {
    int width = -1, height = -1, left = -1, top = -1, right = -1, bottom = -1;
    int start = 0;
    bool defined = false;
    int flags = 0, page_number = -1;
    int columns = 1, gutter = 720;
    bool separator = false;
    std::shared_ptr<const ColumnGrid> grid;

    Columns TextColumns(float body, float scale) const {
        return Columns(body, scale, columns, gutter, separator, grid.get());
    }

    float BodyWidth(float available, float scale) const {
        if (width <= 0) return available;
        const float space = static_cast<float>(width - (left < 0 ? 1440 : left) - (right < 0 ? 1440 : right));
        if (space < 600) return available;
        return (std::min)(available, space * scale / 15.f);
    }
    float BodyHeight(float scale) const {
        const int room = (height > 0 ? height : 16838) - (top < 0 ? 1440 : top) - (bottom < 0 ? 1440 : bottom);
        return (room < 720 ? 13958 : room) * scale / 15.f;
    }
};

enum class Margin : uint8_t { Body, Header, Footer };
enum class Variant : uint8_t { Normal, First, Even };

struct Drawing {
    int width = 0, height = 0, x = 0, y = 0;
    enum class Align { Offset, Start, Center, End };
    Align horizontal = Align::Offset, vertical = Align::Offset;
    std::shared_ptr<Frame> frame;
    std::shared_ptr<Picture> picture;
    float pixel_aspect = 0;
    bool floating = false, page_x = false, page_y = false, column_y = false;
};

struct Split {
    float offset;  // DirectWrite y at the first line on the next page
    float shift;   // accumulated space inserted before that line
    float dx = 0;  // column origin relative to the first slice
};

struct Properties {
    Paper paper;
    Drawing drawing;
    Margin margin = Margin::Body;
    Variant variant = Variant::Normal;
    int before = -1, after = -1, line = 0, rule = 0;
    bool keep_next = false, keep_lines = false, widow = true;
    std::vector<float> line_ends;
    std::vector<Split> splits;
    int measured_column = -1;
    bool column_slices = false;

    float TextY(float y) const {
        for (auto it = splits.rbegin(); it != splits.rend(); ++it)
            if (y >= it->offset) return y + it->shift;
        return y;
    }
    float LocalY(float y) const {
        for (auto it = splits.rbegin(); it != splits.rend(); ++it)
            if (y >= it->offset + it->shift) return y - it->shift;
        return y;
    }
    float TextX(float y) const {
        if (drawing.frame) return drawing.frame->LineX(y);
        if (column_slices) for (auto it = splits.rbegin(); it != splits.rend(); ++it)
            if (y >= it->offset) return it->dx;
        return 0;
    }

    struct Point { float x, y, distance; };
    Point LocalPoint(float x, float y, float width, float height) const {
        if (!column_slices) return {x - TextX(y), LocalY(y), 0};
        Point nearest{0, 0, 1e10f};
        float top = 0, dy = 0, dx = 0;
        for (size_t i = 0; i <= splits.size(); ++i) {
            const float bottom = i < splits.size() ? splits[i].offset : height;
            const float tx = x - dx, ty = y - dy;
            const float distance = (std::max)({0.f, -tx, tx - width}) + (std::max)({0.f, top - ty, ty - bottom});
            if (distance < nearest.distance) nearest = {tx, ty, distance};
            if (!distance || i == splits.size()) break;
            top = bottom;
            dy = splits[i].shift;
            dx = splits[i].dx;
        }
        return nearest;
    }
};

// L records do not introduce runs or character offsets. A margin can contain
// several paragraphs or an entire table, including merged cells.
class Reader {
public:
    void Read(const std::vector<std::wstring_view>& f) {
        if (f.size() < 3) return;
        if (f[1] == L"margin") {
            margin_ = f[2] == L"header" ? Margin::Header : f[2] == L"footer" ? Margin::Footer : Margin::Body;
            variant_ = f.size() < 4 ? Variant::Normal : f[3] == L"first" ? Variant::First :
                       f[3] == L"even" ? Variant::Even : Variant::Normal;
        } else if (f[1] == L"page" && f.size() >= 10) {
            auto& p = Ensure().paper;
            const auto vertical = [](std::wstring_view t) {
                return Number(t.starts_with(L"-") ? t.substr(1) : t);
            };
            p = {Number(f[2]), Number(f[3]), Number(f[4]), vertical(f[5]), Number(f[6]),
                 vertical(f[7]), Number(f[9], 0, 5), true};
            if (f.size() > 12) p.flags = Number(f[12], 0, 255);
            if (f.size() > 13) p.page_number = Number(f[13]);
            if (f.size() > 14) p.columns = Number(f[14], 1, 12);
            if (f.size() > 15) p.gutter = Number(f[15], 720);
            if (f.size() > 16) p.separator = f[16] == L"1";
            if (f.size() > 18) p.grid = ColumnGrid::Read(p.columns, f[17], f[18]);
        } else if (f[1] == L"para" && f.size() >= 7) {
            auto& p = Ensure();
            const int flags = Number(f[2], 4, 7);
            p.keep_next = (flags & 1) != 0;
            p.keep_lines = (flags & 2) != 0;
            p.widow = (flags & 4) != 0;
            p.before = Number(f[3]);
            p.after = Number(f[4]);
            p.line = Number(f[5], 0);
            p.rule = Number(f[6], 0, 2);
        } else if (f[1] == L"float" && f.size() >= 4) {
            auto& d = Ensure().drawing;
            d.width = Number(f[2], 0, 100000000);
            d.height = Number(f[3], 0, 100000000);
            // Legacy Word embeds supply only the inline image extent.
            if (f.size() < 11) return;
            d.x = Signed(f[4]);
            d.y = Signed(f[5]);
            d.page_x = f[6] == L"page";
            d.page_y = f[7] == L"page";
            d.column_y = f[7] == L"margin";
            d.horizontal = Alignment(f[8]);
            d.vertical = Alignment(f[9]);
            d.floating = f[10] != L"inline";
            if (f.size() > 11 || f[10] == L"wrapSquare" || f[10] == L"wrapThrough" || f[10] == L"wrapTight") {
                const auto at = [&](size_t i) { return i < f.size() ? f[i] : std::wstring_view{}; };
                const auto emu = [&](size_t i, int fallback = 0) { return Number(at(i), fallback, 100000000); };
                auto& frame = *(d.frame = std::make_shared<Frame>());
                if (f[10] == L"wrapSquare" || f[10] == L"wrapTight" || f[10] == L"wrapThrough") {
                    frame.wrap = at(11) == L"left" ? Frame::Wrap::Left :
                                 at(11) == L"right" ? Frame::Wrap::Right : Frame::Wrap::Either;
                } else if (f[10] == L"wrapNone" && at(24) == L"1") frame.wrap = Frame::Wrap::Behind;
                frame.left = emu(12);
                frame.top = emu(13);
                frame.right = emu(14);
                frame.bottom = emu(15);
                frame.fill = at(16).substr(0, 8);
                frame.stroke = at(17).substr(0, 8);
                frame.stroke_width = emu(18, 9525);
                frame.vertical = at(19) == L"ctr" ? .5f : at(19) == L"b" ? 1.f : 0.f;
                frame.pad_left = emu(20, 91440);
                frame.pad_top = emu(21, 45720);
                frame.pad_right = emu(22, 91440);
                frame.pad_bottom = emu(23, 45720);
                frame.pct_width = Number(at(25), 0, 1000000);
                frame.pct_height = Number(at(26), 0, 1000000);
                frame.page_width = at(27) == L"page";
                frame.page_height = at(28) == L"page";
                frame.kind = at(29).substr(0, 24);
                frame.Paragraphs(at(30));
                if (f.size() >= 37) {
                    const auto edge = [&](size_t i) { return std::clamp(Signed(f[i]), -1000000, 1000000); };
                    d.picture = std::make_shared<Picture>(edge(31), edge(32), edge(33), edge(34),
                        Number(f[35], 0, 21599999), Number(f[36], 0, 3));
                }
            }
        }
    }
    std::shared_ptr<Properties> Take() {
        if (margin_ != Margin::Body) {
            auto& p = Ensure();
            p.margin = margin_;
            p.variant = variant_;
        }
        return std::move(pending_);
    }

private:
    static int Number(std::wstring_view t, int fallback = -1, int limit = 31680) {
        if (t.empty() || t.size() > 10) return fallback;
        int value = 0;
        for (wchar_t c : t) {
            if (c < L'0' || c > L'9') return fallback;
            value = value * 10 + (c - L'0');
            if (value > limit) return fallback;
        }
        return value;
    }
    static int Signed(std::wstring_view t) {
        return t.starts_with(L"-") ? -Number(t.substr(1), 0, 100000000) : Number(t, 0, 100000000);
    }
    static Drawing::Align Alignment(std::wstring_view t) {
        if (t == L"center") return Drawing::Align::Center;
        if (t == L"left" || t == L"top" || t == L"inside") return Drawing::Align::Start;
        if (t == L"right" || t == L"bottom" || t == L"outside") return Drawing::Align::End;
        return Drawing::Align::Offset;
    }
    Properties& Ensure() {
        if (!pending_) pending_ = std::make_shared<Properties>();
        return *pending_;
    }
    std::shared_ptr<Properties> pending_;
    Margin margin_ = Margin::Body;
    Variant variant_ = Variant::Normal;
};

} // namespace pulse::ui::word
