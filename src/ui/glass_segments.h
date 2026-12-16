#pragma once
// GlassWidget::Segmented with its own labels: the whole LiquidGlassUI lg::Segmented (track, glass
// drop, labels and icons, count beads, hover, per-item disable and the flowing spring) paints the
// choice, so hosts never compose Track + Segment pieces or draw text over the kit.
//
// Label format (parsed in pulse_glass_controls.cpp): entries separated by \n; inside an entry,
// tab-separated: text, width weight, lg::Icon number, "0" = item disabled, ink RRGGBB, count bead
// text, bead colour RRGGBB (trailing empty fields are dropped).
#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>
#include <d2d1.h>
#include "glass_painter.h"
#include "pulse_glass_style.h"
#ifdef PULSE_NATIVE_GLASS_UI
#include <lg/Icons.h>
#else
// Stock builds have no LiquidGlassUI: Widget() declines, so only the names must exist.
namespace lg {
enum class Icon : unsigned short {
    None, List, LayoutGrid, Rows3, Image01, Type, NotepadText, KitSparkle, ArrowUp02, ArrowDown02, Square,
    Layout2Column, Layout2Row, Layout01, Search01, PaintBoard, Library, Files01, Folder01, File01, Settings02,
    Menu01, InformationCircle, Star, Clock01, Tag01, Archive, Sorting01, FilterHorizontal, Eye, Text, Layers01,
    Image, Box, Sparkle, ZoomInArea, Combine, Pencil, Code, BookOpen01
};
}
#endif

namespace pulse::ui {

struct SegmentItem {
    std::wstring text;
    lg::Icon icon = lg::Icon::None;
    bool enabled = true;
    D2D1_COLOR_F ink{};          // a > 0: a warning tint for this label (a conflict count in red)
    std::wstring badge;          // a count bead after the label ("Installed 12")
    D2D1_COLOR_F badge_tint{};   // a > 0: the bead's colour (accent while updates wait)
};

struct SegmentLabels {
    std::wstring text;
    int count = 0;
    static std::wstring Hex(D2D1_COLOR_F c) {
        if (c.a <= 0.0f) return {};
        const auto byte = [](float v) { return static_cast<unsigned>((std::clamp)(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
        wchar_t hex[8];
        swprintf_s(hex, L"%02X%02X%02X", byte(c.r), byte(c.g), byte(c.b));
        return hex;
    }
    SegmentLabels& Add(const SegmentItem& item, float weight = 0.0f) {
        if (count++) text += L'\n';
        const std::wstring fields[7] = {
            item.text,
            weight > 0.0f ? std::to_wstring(static_cast<int>(weight + 0.5f)) : std::wstring(),
            item.icon != lg::Icon::None ? std::to_wstring(static_cast<int>(item.icon)) : std::wstring(),
            item.enabled ? std::wstring() : std::wstring(L"0"),
            Hex(item.ink), item.badge, Hex(item.badge_tint)};
        int last = 0;
        for (int i = 1; i < 7; ++i) if (!fields[i].empty()) last = i;
        for (int i = 0; i <= last; ++i) {
            if (i) text += L'\t';
            text += fields[i];
        }
        return *this;
    }
    SegmentLabels& Add(std::wstring_view label, float weight = 0.0f, lg::Icon icon = lg::Icon::None) {
        SegmentItem item;
        item.text = label;
        item.icon = icon;
        return Add(item, weight);
    }
};

// One library lg::Segmented per row of `slots` (wrapped rows share a top). Each cell is as wide as
// its slot (half the gap to each neighbour included), so the kit's cells sit over Pulse's hit
// tests; only the selected item's row carries the glass drop (`selected` = -1: none). `track`, if
// given, is the single row's outer bounds when the host pads its cells inside a groove. Returns
// false when liquid glass is off, and the host keeps its plain fallback.
template <class ItemAt>
bool NativeSegments(PulseGlassStyle& glass, const D2D1_RECT_F* slots, int count, int selected,
                    ItemAt&& item_at, bool enabled = true, const D2D1_RECT_F* track = nullptr) {
    if (count <= 0 || !glass.Active()) return false;
    bool drawn = true;
    for (int start = 0; start < count;) {
        int end = start;
        while (end + 1 < count && slots[end + 1].top == slots[start].top) ++end;
        D2D1_RECT_F row = D2D1::RectF(slots[start].left, slots[start].top, slots[end].right, slots[end].bottom);
        if (track && start == 0 && end == count - 1) row = *track;
        SegmentLabels labels;
        for (int i = start; i <= end; ++i) {
            SegmentItem cell = item_at(i);
            if (cell.text.empty() && cell.icon == lg::Icon::None) cell.text = L" ";
            const float left = i == start ? row.left : (slots[i - 1].right + slots[i].left) * 0.5f;
            const float right = i == end ? row.right : (slots[i].right + slots[i + 1].left) * 0.5f;
            labels.Add(cell, (std::max)(1.0f, right - left));
        }
        glass::ControlState state{};
        state.enabled = enabled;
        const int local = selected >= start && selected <= end ? selected - start : -1;
        drawn = glass.Widget(GlassWidget::Segmented, row, state, {}, static_cast<float>(local), end - start + 1,
                             labels.text) && drawn;
        start = end + 1;
    }
    return drawn;
}

}  // namespace pulse::ui
