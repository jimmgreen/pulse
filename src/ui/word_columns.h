#pragma once

#include <algorithm>
#include <memory>
#include <string_view>

namespace pulse::ui::word {

struct ColumnGrid {
    int widths[12]{}, gaps[12]{};
    int total = 0;

    static std::shared_ptr<const ColumnGrid> Read(int count, std::wstring_view sizes, std::wstring_view spaces) {
        if (count < 2 || count > 12 || sizes.size() > 72 || spaces.size() > 72) return {};
        const auto next = [](std::wstring_view& items) {
            const auto part = items.substr(0, items.find(L','));
            if (part.empty() || part.size() > 5) return -1;
            items.remove_prefix(part.size() + (part.size() < items.size() ? 1 : 0));
            int n = 0;
            for (const auto c : part) {
                if (c < L'0' || c > L'9') return -1;
                n = 10 * n + (c - L'0');
            }
            return n <= 31680 ? n : -1;
        };
        auto grid = std::make_shared<ColumnGrid>();
        for (int i = 0; i < count; ++i) {
            grid->widths[i] = next(sizes);
            grid->gaps[i] = next(spaces);
            if (grid->widths[i] <= 0 || grid->gaps[i] < 0) return {};
            grid->total += grid->widths[i] + grid->gaps[i];
        }
        if (!sizes.empty() || !spaces.empty() || grid->gaps[count - 1]) return {};
        return grid;
    }
};

// Measure against the actual preview body. An unreadably narrow column
// becomes a single-column reading view without changing document order.
struct Columns {
    int count = 1;
    float width = 0, gap = 0;
    bool rule = false;
    const ColumnGrid* grid = nullptr;
    float unit = 0;

    Columns(float body, float scale, int requested, int twips, bool separator, const ColumnGrid* custom) : width(body) {
        if (requested < 2 || requested > 12) return;
        if (custom) {
            unit = body / custom->total;
            float narrow = body;
            for (int i = 0; i < requested; ++i) narrow = (std::min)(narrow, unit * custom->widths[i]);
            if (narrow < 104.f * scale) return;
            grid = custom;
            width = narrow;
            count = requested;
            rule = separator;
            return;
        }
        const float spacing = (std::min)(twips * scale / 15.f, body / (requested * 3.f));
        const float room = (body - spacing * (requested - 1)) / requested;
        if (room < 104.f * scale) return;
        count = requested;
        width = room;
        gap = spacing;
        rule = separator;
    }

    float Width(int column) const {
        return grid && column >= 0 && column < count ? grid->widths[column] * unit : width;
    }
    float Offset(int column) const {
        if (!grid) return column * (width + gap);
        int left = 0;
        for (int i = 0; i < column; ++i) left += grid->widths[i] + grid->gaps[i];
        return left * unit;
    }
    float Divider(int column) const {
        return Offset(column) - (grid ? grid->gaps[column - 1] * unit : gap) * .5f;
    }
};

}  // namespace pulse::ui::word
