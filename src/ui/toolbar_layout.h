#pragma once
#include "responsive_chrome_layout.h"
#include <d2d1.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

namespace pulse::ui {
inline float NavigationStep(float available, float scale) {
    return (available < 500 * scale ? 26.0f : 34.0f) * scale;
}
inline D2D1_RECT_F NavigationButtonAt(float x, float y, float scale, float step) {
    return {x, y, x + step - 4 * scale, y + 32 * scale};
}
// Toolbar pins: the pinned commands (自定义工具栏), then the pinned apps.
constexpr int kToolbarCommandPins = 34;   // = app::kMaxToolbarTools (every tool)
constexpr int kToolbarAppPins = 8;
// Glyphs of the split and column-view tools (no icon-font meaning; mapped in
// command_icons.h). The toolbar draws the split pin as the current layout.
inline constexpr const wchar_t* kToolbarSplitGlyph = L"\xF5B0";
inline constexpr const wchar_t* kToolbarColumnsGlyph = L"\xF5B1";
constexpr int kToolbarPinSlots = kToolbarCommandPins + kToolbarAppPins;
// One pin: the icon, the step from one slot to the next (icon + the 4 DIP
// between them), and the extra lead a user separator takes before its pin.
constexpr float kPinIcon = 30.0f;
constexpr float kPinStep = 34.0f;
constexpr float kPinDivider = 9.0f;
struct ToolbarPinOptions {
    std::array<int,3> view_slots{-1,-1,-1}; // view controls inserted among the first zone's pins
    // The command row's other two drop zones (app::kToolbarZoneViewLeft /
    // ViewRight, toolbar_tools.h): bit i is a pin in that zone. A pin in
    // neither sits in the default zone, the row right of 新建.
    uint64_t view_left_mask = 0;
    uint64_t view_right_mask = 0;
    // Prefs from before the zones kept a ::right marker: the tools after it are
    // the left-of-the-views zone. Only read when neither mask is set.
    int right_from = -1;
    int app_from = -1;          // index of the first app pin (a short gap goes before it)
    bool drop_mode = false;     // a file drag is over the window: pins also in the narrow tier
    float label_width = 0.0f;   // drop mode: "拖到软件上打开" / "固定到工具栏" ahead of the pins
    uint64_t separators = 0;    // bit i: the user's separator before pin i (app::ToolbarSeparatorMask)
    std::array<int, 3> view_order{0, 1, 2}; // sort, filter, group identities
    uint64_t hidden = 0;        // saved slots that must not occupy space or take a hit
    // Labelled pins (命令栏在底部 with 按钮文字): a pin's icon + name width, 0 = icon only.
    // Used only when every shown pin fits with its name; otherwise all are icons.
    std::array<float, kToolbarPinSlots> widths{};
    // 自定义 (the row's fold entry): a fixed slot at the left end of the last
    // zone, always shown — it is not a pin, so it is never dragged or hidden.
    bool more_shown = true;
};
struct ToolbarLayout {
    std::array<D2D1_RECT_F, 4> navigation{};
    D2D1_RECT_F address{}, search{}, create{};
    D2D1_RECT_F sort{}, filter{}, overflow{};
    // Whether the row has a fold entry (the fixed 自定义 slot). False only when
    // the caller turns it off: what does not fit is then only in 自定义工具栏.
    bool overflow_shown = false;
    int overflow_pin = -1;      // kept for older callers: the entry is not a pin now
    D2D1_RECT_F group{};   // "Group" button / active chip (empty when not offered)
    std::array<D2D1_RECT_F, 8> commands{};
    std::array<D2D1_RECT_F, kToolbarPinSlots> pins{};   // pinned commands, then pinned apps
    D2D1_RECT_F pin_label{};   // drop mode only (ToolbarPinOptions::label_width)
    uint64_t pin_dividers = 0; // bit i: a separator is drawn before pins[i] (both pins shown)
    bool narrow = false;       // the narrow tier: every pin waits in More
    D2D1_RECT_F address_text{};
    NavigationTier navigation_tier = NavigationTier::Full;
    bool refresh_inside = false;
    bool merged_search = false;
    D2D1_RECT_F tab_list{};    // 标签页 off: the tab switcher in the title bar
    // Two bands (commands in the address row, one pane): the pane header's
    // details / icons segment and its view menu, folded into the address row.
    D2D1_RECT_F view_details{}, view_icons{}, view_menu{};
    // The three drop zones: [0] the free slot past the first zone's last pin,
    // [1] the second zone's leftmost slot, [2] the third zone's first slot (its
    // fixed 自定义 entry). Empty when the zone has no place on the row.
    std::array<D2D1_RECT_F, 3> zone_slots{};
    float left_pins_end = 0.0f;   // right edge of the first zone (the create button when empty)
    float near_zone_left = 0.0f;  // where the second zone starts on the row
    float view_zone_right = 0.0f; // right edge of 排序/筛选/分组: past it a drop is zone 2
    float apps_left = 0.0f;       // pinned apps dock left of the chip / view group
    float chip_edge = 0.0f;       // selection chip's right edge; its width pushes the apps left
    float chip_width = 0.0f;
};

// The two blocks a dragged command pin can be let go over (see
// MakeToolbarDropArea): each one icon wider than the icons it holds. The long
// empty stretch between them is not a drop area, so the row never re-flows while
// the pointer crosses the middle and there is no seam inside the void to bounce
// on.
struct ToolbarDropArea {
    float left_end = 0.0f;    // the left block: its last icon plus one free slot
    float right_start = 0.0f; // the right block: its leftmost icon minus one free slot
    float views_left = 0.0f;  // 排序/筛选/分组 start here (neutral: nothing moves)
    float views_right = 0.0f; // past this the row's right-hand zone begins
};
inline ToolbarDropArea MakeToolbarDropArea(const ToolbarLayout& layout, float scale) {
    ToolbarDropArea area;
    area.views_right = layout.view_zone_right;
    area.views_left = layout.view_zone_right;
    const auto narrower = [&area](const D2D1_RECT_F& r) {
        if (r.right > r.left) area.views_left = std::min(area.views_left, r.left);
    };
    narrower(layout.sort);
    narrower(layout.filter);
    narrower(layout.group);
    const float left_edge = layout.left_pins_end > 0.0f ? layout.left_pins_end : layout.create.right;
    area.left_end = layout.zone_slots[0].right > layout.zone_slots[0].left
        ? layout.zone_slots[0].right : left_edge + kPinIcon * scale;
    area.left_end = std::min(area.left_end, area.views_left);
    // The right block starts at its leftmost icon: the second zone's first icon
    // when it has any, the free slot against the view group when it has none.
    // 区 1 空着时也留两格：拖进区 1 的落点不能只有「紧贴视图组」的 30 DIP。
    const float block_left = layout.near_zone_left > 0.0f ? layout.near_zone_left
        : std::max(area.left_end, area.views_left - 2.0f * kPinIcon * scale);
    area.right_start = std::clamp(block_left - kPinIcon * scale, area.left_end, area.views_left);
    return area;
}
inline bool ToolbarDropInLeft(const ToolbarDropArea& a, float x) { return x <= a.left_end; }
inline bool ToolbarDropInRight(const ToolbarDropArea& a, float x) { return x >= a.right_start; }
// Over the view controls the row keeps every place it has (no re-zone, no swap).
inline bool ToolbarDropNeutral(const ToolbarDropArea& a, float x) {
    return a.views_left < a.views_right && x >= a.views_left && x <= a.views_right;
}

inline float SelectionChipSpan(float scale, float label_width, int n);

// search_min_dip widens the search field while a search is active or being
// edited, borrowing from the address bar but leaving it at least 120 DIP.
inline ToolbarLayout MakeToolbarLayout(float width, float scale, float top, float margin, float create_width,
                                      float left, float filter_expand = 0.0f, float search_min_dip = 0.0f,
                                      float group_width = 0.0f, float sort_width = 0.0f,
                                      float filter_width = 0.0f, int pin_count = 0,
                                      float selection_span = 0.0f, const ToolbarPinOptions& pin_options = {},
                                      bool can_forward = true, float search_pref_dip = 0.0f,
                                      float bar_dip = 44.0f) {
    ToolbarLayout out;
    const float available = width - left;
    const auto navigation = MakeResponsiveNavigation(width, left, top, margin, scale, can_forward, search_min_dip,
                                                     search_pref_dip, bar_dip);
    // The command row's controls: min(32, bar - 8) tall, centred in the second row.
    const float command_h = (std::min)(32.0f, bar_dip - 8.0f) * scale;
    const float command_top = top + bar_dip * scale + (bar_dip * scale - command_h) * 0.5f;
    const float command_bottom = command_top + command_h;
    out.navigation = navigation.navigation;
    out.address = navigation.address;
    out.search = navigation.search;
    out.address_text = navigation.address_text;
    out.navigation_tier = navigation.tier;
    out.refresh_inside = navigation.refresh_inside;
    out.merged_search = navigation.merged;
    const bool overflow = available < 540*scale;
    float x = left + margin;
    out.create = {left+margin,command_top,left+margin+create_width,command_bottom};
    out.narrow = overflow;
    // Toolbar picker T3d: cut .. delete and split / details / columns are
    // tools like any other now (toolbar_tools), drawn as pins; `commands`
    // stays empty.
    x = out.create.right;
    // Left cluster ends here: 新建 + file commands ("act on files"), plus the
    // pinned commands placed below.
    float left_end = x + 8*scale;
    const float row_right = width - margin;
    const int pin_total = std::min(pin_count, kToolbarPinSlots);
    const bool drop_mode = pin_options.drop_mode;
    const bool zones_shown = !overflow || drop_mode;
    const float pin_w = kPinIcon*scale;
    const float pin_step = kPinStep*scale;
    const float pin_divider = kPinDivider*scale;
    // 自定义工具栏 is fixed at the left edge of the right-hand (More) zone.
    // Zone 2 pins are placed to its right by dragging, up to the row margin.
    // The cluster is anchored to the right margin as a whole; without zone 2
    // pins this is simply the single customize button at the right end.
    out.overflow = {row_right-32*scale,command_top,row_right,command_bottom};
    float view_end = out.overflow.left-8*scale;
    // An open filter (filter_expand > 0) asks for 200 DIP to type in: the
    // pinned commands and apps fold into More, the view labels to icons and
    // the selection chip to its smallest form (more, clear) first. That
    // happens as the field starts to open, not midway through the animation.
    const bool filter_open = filter_expand > 0.0f;
    // 自定义工具栏 → 排序与筛选: a negative sort / filter width hides that
    // button (an open filter shows anyway); a hidden group passes 0.
    const std::array<bool,3> left_view{
        !overflow && pin_options.view_slots[0]>=0 && sort_width>=0,
        !overflow && !filter_open && pin_options.view_slots[1]>=0 && filter_width>=0,
        !overflow && pin_options.view_slots[2]>=0 && group_width>0};
    const std::array<float,3> left_width{
        available>=700*scale ? (sort_width>0?sort_width:88*scale) : 32*scale,
        available>=700*scale ? (filter_width>0?(filter_width<=32*scale?filter_width:std::max(filter_width,64*scale)):88*scale) : 32*scale,
        group_width};
    std::array<D2D1_RECT_F,3> left_rects{};
    const bool sort_shown = sort_width >= 0.0f && !left_view[0];
    const bool filter_shown = (filter_width >= 0.0f || filter_open) && !left_view[1];
    if(left_view[2])group_width=0;
    const float filter_open_w = 200*scale;
    const float chip_span = filter_open ? std::min(selection_span, SelectionChipSpan(scale, 0.0f, 0)) : selection_span;
    const float view_min = (sort_shown ? 38*scale : 0.0f) + (filter_shown ? 32*scale : 0.0f) +
                           (group_width > 0.0f ? 38*scale : 0.0f) +
                           (filter_open ? filter_open_w - 32*scale + chip_span : 0.0f);
    // The three zones (app::kToolbarZoneLeft / ViewLeft / ViewRight). A legacy
    // ::right marker, read only when neither zone list is saved, makes the tools
    // after it the left-of-the-views zone.
    uint64_t near_mask = pin_options.view_left_mask;
    if ((near_mask | pin_options.view_right_mask) == 0 && pin_options.right_from > 0)
        for (int i = pin_options.right_from; i < pin_total; ++i) near_mask |= uint64_t{1} << i;
    const uint64_t far_mask = pin_options.view_right_mask;
    // Zone 2 owns the right end and is placed first: 自定义 first, then its
    // draggable pins rightwards. When tight, pins fold from the left of that
    // run so the pins nearest the margin stay put.
    std::array<int, kToolbarPinSlots> far_pins{};
    int far_count = 0;
    for (int i = 0; i < pin_total; ++i)
        if ((far_mask >> i & 1) && !(pin_options.hidden >> i & 1)) far_pins[static_cast<size_t>(far_count++)] = i;
    const auto far_span_of = [&](int first) {
        // Reserve the fixed customize entry and its 4 DIP lead to the first pin.
        float w = pin_w;
        int n = 1;
        for (int k = first; k < far_count; ++k) {
            const int p = far_pins[static_cast<size_t>(k)];
            w += (n > 0 ? pin_step : pin_w) + ((pin_options.separators >> p & 1) ? pin_divider : 0.0f);
            ++n;
        }
        return w;
    };
    float far_span = far_span_of(0);
    int far_first = 0;
    const float far_floor = out.create.right + 13*scale + view_min;
    while (zones_shown && far_first < far_count && row_right-far_span < far_floor) {
        ++far_first;
        far_span = far_span_of(far_first);
    }
    if (zones_shown) view_end = row_right-far_span-8*scale;
    const int apps_from = (pin_options.app_from > 0 && pin_options.app_from < pin_total)
        ? pin_options.app_from : pin_total;
    const float chip_w = chip_span > 0.0f && !overflow ? std::max(0.0f, chip_span - 23.0f*scale) : 0.0f;
    const float sort_label_w = sort_shown ? (sort_width > 0.0f ? sort_width : 88*scale) : 0.0f;
    const float filter_label_w = filter_shown
        ? (filter_width > 0.0f ? (filter_width <= 32*scale ? filter_width : std::max(filter_width, 64*scale))
                              : 88*scale) : 0.0f;
    // Labels are the lowest-priority use of width. Decide them before folding
    // pins: if every pin/app fits with labels, labels stay; otherwise labels
    // collapse first and the pins get the freed room. Using the width threshold
    // alone here made pin counts non-monotonic at 700 DIP: pins had already
    // folded while labels were wide, then reappeared when labels became icons.
    float pinned_width = 0.0f;
    int pinned_n = 0;
    for (int i = 0; i < pin_total; ++i) {
        if (pin_options.hidden >> i & 1) continue;
        const float w = pin_options.widths[static_cast<size_t>(i)] > 0.0f
            ? pin_options.widths[static_cast<size_t>(i)] : pin_w;
        pinned_width += w + (pinned_n > 0 ? 4.0f*scale : 0.0f);
        if (pinned_n > 0 && (pin_options.separators >> i & 1)) pinned_width += pin_divider;
        ++pinned_n;
    }
    const int view_n = (sort_label_w > 0.0f ? 1 : 0) + (filter_label_w > 0.0f ? 1 : 0) +
                       (group_width > 0.0f ? 1 : 0);
    const float labels_block = sort_label_w + filter_label_w + (group_width > 0.0f ? group_width : 0.0f) +
                               (view_n > 1 ? static_cast<float>(view_n - 1)*6.0f*scale : 0.0f);
    const float content_with_labels = 13.0f*scale + pinned_width +
        (pinned_n > 0 ? 8.0f*scale : 0.0f) + (chip_w > 0.0f ? chip_w + 8.0f*scale : 0.0f) +
        10.0f*scale + labels_block + 8.0f*scale + pin_w + 8.0f*scale;
    const bool show_view_labels = !filter_open && available >= 700.0f*scale &&
        out.create.right + content_with_labels <= row_right;
    // Measured labelled widths, or icon-only when the row must give up labels
    // before it starts folding pinned commands.
    float sort_w = show_view_labels ? sort_label_w : (sort_shown ? 32.0f*scale : 0.0f);
    float filter_base = show_view_labels ? filter_label_w : (filter_shown ? 32.0f*scale : 0.0f);
    float group_w = group_width;
    // Priority collapse when the labels do not fit: icon-only sort / filter
    // first, then a narrower group chip (never below its icon).
    const float room = view_end - (out.create.right + 13*scale);
    auto block_of = [&](float filter) {
        const int n = (sort_shown ? 1 : 0) + (filter_shown ? 1 : 0) + (group_w > 0.0f ? 1 : 0);
        return (sort_shown ? sort_w : 0.0f) + (filter_shown ? filter : 0.0f) + (group_w > 0.0f ? group_w : 0.0f) +
               (n > 1 ? static_cast<float>(n-1)*6*scale : 0.0f);
    };
    if (block_of(filter_base) > room) {
        if (sort_shown) sort_w = 32*scale;
        if (filter_shown) filter_base = 32*scale;
    }
    const float filter_goal = !filter_shown ? 0.0f : filter_open ? std::max(filter_base, filter_open_w) : filter_base;
    if (sort_shown && block_of(filter_goal) > room) sort_w = 32*scale;
    if (group_w > 0.0f && block_of(filter_goal) > room)
        group_w = std::max(32*scale, group_w-(block_of(filter_goal)-room));
    const float filter_max = std::clamp(room-block_of(0.0f),filter_base,220*scale);
    const float filter_w = !filter_shown ? 0.0f
        : filter_base + (filter_max-filter_base)*std::clamp(filter_expand,0.0f,1.0f);
    // Still too narrow to right-align: start right after 新建 instead.
    x = std::max(out.create.right + 13*scale, view_end-block_of(filter_w));
    // Keep semantic rects for painting/hit testing while placing controls in
    // the saved order. Hidden controls take no space or separator.
    const std::array<float, 3> widths{sort_shown ? sort_w : 0.0f,
        filter_shown ? filter_w : 0.0f, group_width > 0.0f ? group_w : 0.0f};
    std::array<D2D1_RECT_F*, 3> rects{&out.sort, &out.filter, &out.group};
    std::array<bool, 3> placed{};
    bool shown = false;
    const auto place = [&](int index) {
        if (index < 0 || index >= 3 || placed[index]) return;
        placed[index] = true;
        const float w = widths[index];
        if (w > 0.0f && shown) x += 6*scale;
        *rects[index] = {x, command_top, x+w, command_bottom};
        x += w;
        shown = shown || w > 0.0f;
    };
    for (int index : pin_options.view_order) place(index);
    for (int index = 0; index < 3; ++index) place(index);
    for(int i=0;i<3;++i) if(left_view[i]) *rects[i]=left_rects[i];
    // The view group's edges: zone 1 ends at its left, zone 2 starts at its right.
    float cluster_left = view_end;
    float cluster_right = view_end;
    for (int i = 0; i < 3; ++i) {
        if (rects[i]->right <= rects[i]->left) continue;
        cluster_left = std::min(cluster_left, rects[i]->left);
        cluster_right = std::max(cluster_right, rects[i]->right);
    }
    out.view_zone_right = cluster_right;
    // The selection chip sits between the pinned apps and the view controls.
    // A wider chip pushes only the apps left; 排序/筛选/分组 never move.
    float dock_right = cluster_left - 10.0f*scale;
    if (chip_w > 0.0f) {
        out.chip_edge = dock_right;
        out.chip_width = chip_w;
        dock_right -= chip_w + 8.0f*scale;
    }
    float app_span = 0.0f;
    if (!drop_mode && zones_shown && apps_from > 0 && apps_from < pin_total) {
        int n = 0;
        for (int i = apps_from; i < pin_total; ++i) {
            if (pin_options.hidden >> i & 1) continue;
            app_span += n == 0 ? pin_w : pin_step + ((pin_options.separators >> i & 1) ? pin_divider : 0.0f);
            ++n;
        }
    }
    if (app_span > 0.0f) {
        const float floor_x = out.create.right + 13.0f*scale;
        float span = 0.0f;
        int take = 0;
        for (int i = apps_from; i < pin_total; ++i) {
            if (pin_options.hidden >> i & 1) continue;
            const float step = take == 0 ? 0.0f
                : pin_step + ((pin_options.separators >> i & 1) ? pin_divider : 0.0f);
            if (span + step + pin_w > dock_right - floor_x) break;
            span += step;
            ++take;
        }
        if (take > 0) {
            out.apps_left = dock_right - (span + pin_w);
            float ax = out.apps_left;
            int placed_apps = 0;
            for (int i = apps_from; i < pin_total && placed_apps < take; ++i) {
                if (pin_options.hidden >> i & 1) continue;
                if (placed_apps > 0) {
                    const bool divider = pin_options.separators >> i & 1;
                    ax += pin_step + (divider ? pin_divider : 0.0f);
                    if (divider) out.pin_dividers |= uint64_t{1} << i;
                }
                out.pins[static_cast<size_t>(i)] = {ax, command_top, ax+pin_w, command_bottom};
                ++placed_apps;
            }
        }
    }
    // Zone 1 (left of the views) packs rightwards against the apps / chip, so
    // its pins keep toolbar order and its left edge bounds zone 0.
    const float near_right = out.apps_left > 0.0f ? out.apps_left - 8.0f*scale : dock_right;
    std::array<int, kToolbarPinSlots> near_pins{};
    int near_count = 0;
    for (int i = 0; i < pin_total; ++i)
        if ((near_mask >> i & 1) && !(pin_options.hidden >> i & 1)) near_pins[static_cast<size_t>(near_count++)] = i;
    const auto near_span_of = [&](int first) {
        float w = 0.0f;
        int n = 0;
        for (int k = first; k < near_count; ++k) {
            const int p = near_pins[static_cast<size_t>(k)];
            w += (n > 0 ? pin_step : pin_w) + ((pin_options.separators >> p & 1) ? pin_divider : 0.0f);
            ++n;
        }
        return w;
    };
    float near_span = near_span_of(0);
    int near_first = 0;
    const float near_floor = out.create.right + 13*scale;
    while (zones_shown && near_first < near_count && near_right - near_span < near_floor) {
        ++near_first;
        near_span = near_span_of(near_first);
    }
    if (zones_shown) out.near_zone_left = near_count > near_first ? near_right - near_span : 0.0f;
    // Zone 0 (right of 新建) flows rightwards and stops where zone 1 begins.
    const float left_bound = out.near_zone_left > 0.0f ? out.near_zone_left - 8.0f*scale : near_right;
    if ((!overflow || drop_mode) &&
        (pin_count > 0 || left_view[0] || left_view[1] || left_view[2] || (drop_mode && pin_options.label_width > 0.0f))) {
        const int count = std::min(pin_count, kToolbarPinSlots);
        const bool gap = pin_options.app_from > 0 && pin_options.app_from < count;
        float px = out.create.right + 13.0f*scale;   // 13 DIP after 新建 (a divider at 6)
        if (drop_mode && pin_options.label_width > 0.0f) {
            const float all = pin_options.label_width + 4*scale + static_cast<float>(count)*pin_step;
            if (px+all+8*scale <= left_bound) {
                out.pin_label = {px,command_top,px+pin_options.label_width,command_bottom};
                px = out.pin_label.right + 4*scale;
                left_end = px + 4*scale;
            }
        }
        auto insert_views = [&](int slot) {
            for(int view:pin_options.view_order) {
                if(view<0 || view>=3 || !left_view[view] || std::min(pin_options.view_slots[view],count)!=slot)continue;
                const float w=left_width[view];
                if(px+w+8*scale>left_bound)continue;
                left_rects[view]={px,command_top,px+w,command_bottom};
                px+=w+6*scale;left_end=px+8*scale;
            }
        };
        bool labels = false;
        for (int i=0;i<count;++i) labels = labels || pin_options.widths[static_cast<size_t>(i)] > 0.0f;
        if (labels) {
            float need = 0.0f;
            for (int i=0;i<count;++i) {
                if (pin_options.hidden >> i & 1) continue;
                if ((near_mask >> i & 1) || (far_mask >> i & 1)) continue;
                const float w = pin_options.widths[static_cast<size_t>(i)];
                need += (w > 0.0f ? w : 30*scale) + 4*scale + ((pin_options.separators >> i & 1) ? 9*scale : 0.0f);
            }
            labels = px + need + 8*scale <= left_bound;
        }
        bool pending_divider = false;
        bool placed_pin = false;
        for (int i=0;i<count;++i) {
            if (i >= apps_from && !drop_mode) break;
            insert_views(i);
            pending_divider |= i > 0 && (pin_options.separators >> i & 1);
            if (pin_options.hidden >> i & 1) continue;
            // The other two zones are laid out beside the view group.
            if ((near_mask >> i & 1) || (far_mask >> i & 1)) { pending_divider = false; continue; }
            // The user's separators take the same 9 DIP as the gap before the apps.
            const bool divider = placed_pin && pending_divider;
            const float lead = (placed_pin && gap && i == pin_options.app_from) || divider ? pin_divider : 0.0f;
            const float pw = labels && pin_options.widths[static_cast<size_t>(i)] > 0.0f
                ? pin_options.widths[static_cast<size_t>(i)] : pin_w;
            if (px+lead+pw+8*scale > left_bound) break;
            px += lead;
            if (divider) out.pin_dividers |= uint64_t{1} << i;
            out.pins[i] = {px,command_top,px+pw,command_bottom};
            placed_pin = true;
            pending_divider = false;
            px += pw + 4*scale;
            left_end = px + 8*scale;
        }
        insert_views(count);
        // The zone's next free slot: where a pin let go past the last one lands.
        out.zone_slots[0] = {px, command_top, px+pin_w, command_bottom};
    }
    // Where the first zone ends: the first pin outside it starts here.
    out.left_pins_end = left_end > 0.0f ? left_end - 8.0f*scale : 0.0f;
    // Zone 1's pins, packed rightwards against the view group.
    if (zones_shown && near_count > near_first) {
        float nx = near_right - near_span;
        out.zone_slots[1] = {nx, command_top, nx+pin_w, command_bottom};
        int n = 0;
        for (int k = near_first; k < near_count; ++k) {
            const int p = near_pins[static_cast<size_t>(k)];
            if (n > 0) {
                const bool divider = pin_options.separators >> p & 1;
                nx += 4.0f*scale + (divider ? pin_divider : 0.0f);
                if (divider) out.pin_dividers |= uint64_t{1} << p;
            }
            out.pins[static_cast<size_t>(p)] = {nx, command_top, nx+pin_w, command_bottom};
            nx += pin_w;
            ++n;
        }
    } else if (zones_shown) {
        // Nothing pinned here yet: its first slot sits against the view group.
        out.zone_slots[1] = {near_right - pin_w, command_top, near_right, command_bottom};
    }
    // Zone 2: 自定义 sits first, then its pins flow rightwards to the margin.
    if (zones_shown) {
        float fx = row_right - far_span;
        out.overflow = {fx, command_top, fx+pin_w, command_bottom};
        fx += pin_w;
        // The first free cell in the More zone is immediately to the right of
        // the customize button, so a drag can join zone 2 even while it is empty.
        out.zone_slots[2] = {fx+4.0f*scale, command_top, fx+4.0f*scale+pin_w, command_bottom};
        for (int k = far_first; k < far_count; ++k) {
            const int p = far_pins[static_cast<size_t>(k)];
            const bool divider = pin_options.separators >> p & 1;
            fx += 4.0f*scale + (divider ? pin_divider : 0.0f);
            if (divider) out.pin_dividers |= uint64_t{1} << p;
            out.pins[static_cast<size_t>(p)] = {fx, command_top, fx+pin_w, command_bottom};
            fx += pin_w;
        }
    }
    out.overflow_shown = out.overflow.right > out.overflow.left;
    return out;
}

// Selection context (prototype note 4): up to kSelChipMaxActions commands of
// the Pulse item menu in prototype priority (标签, 复制路径, ...; not filtered
// by the right-click menu's visibility settings), then "more" (the full item
// menu) and "clear".
// Priority collapse: the label goes first, then trailing quick actions;
// "more" and "clear" stay. An empty chip means it does not fit at all.
struct SelectionChipAction {
    int command = 0;
    std::wstring glyph;
    std::wstring label;   // tooltip, with the shortcut
    std::wstring name;    // the bare name: the two bands' floating chip shows it beside the icon
    bool danger = false;  // 删除: the two bands' chip draws it in the danger colour
    bool enabled = true;
    bool checked = false; // toolbar toggle tools: the setting is on
    bool situational = false; // offered because of the moment (split, two folders, ...): accent island
    std::wstring why;         // situational: its condition (多选时), shown in the tooltip
    int badge_count = 0;
    bool folded = false;   // the cap left actions out: ⋯ carries a dot
    bool visible = true; // a hidden toolbar pin preserves its saved slot, not its geometry
};
// Four parts (toolbar redesign §5): the count (a click opens the selection
// menu), up to 2 situational actions, up to 4 of the user's actions, then
// 固定到…, more and clear.
constexpr int kSelChipSituational = 2;
constexpr int kSelChipCommon = 6;   // the most AppPrefs::selection_chip_cap allows
constexpr int kSelChipMaxActions = kSelChipSituational + kSelChipCommon;
constexpr int kSelChipPin = kSelChipMaxActions;
constexpr int kSelChipMore = kSelChipMaxActions + 1;
constexpr int kSelChipClear = kSelChipMaxActions + 2;
constexpr int kSelChipSlots = kSelChipMaxActions + 3;
constexpr int kSelChipLabel = kSelChipSlots;   // hit index of the count
// A user action dragged in the toolbar chip: drawn at its slot + (dx, dy),
// the others make room at `target`; `out` (off the chip) removes it on drop.
struct SelectionChipDragState {
    int index = -1, target = -1;
    float dx = 0.0f, dy = 0.0f;
    bool out = false;
};
void SetSelectionChipDrag(const void* renderer, const SelectionChipDragState& state);
struct ToolbarSelectionChip {
    D2D1_RECT_F chip{}, label{};
    std::array<D2D1_RECT_F, kSelChipSlots> buttons{};   // quick actions, pin to, more, clear
};
// Chip width with `n` quick actions (label_width 0 = no label).
inline float SelectionChipWidth(float scale, float label_width, int n) {
    // More and clear (固定到… is one of the actions since 1.0.63); a divider
    // after the count and one before More when there are actions.
    const float buttons = static_cast<float>((n + 2)*30 - 2)*scale + (n > 0 ? 7*scale : 0.0f);
    const float label = label_width > 0.0f ? 10*scale + label_width + 4*scale + (n > 0 ? 7*scale : 0.0f) : 4*scale;
    return label + buttons + 4*scale;
}
// Room the chip asks of the toolbar row: the 13 DIP lead (divider) and the
// 10 DIP gap before the view group included.
inline float SelectionChipSpan(float scale, float label_width, int n) {
    return 13*scale + SelectionChipWidth(scale, label_width, std::clamp(n, 0, kSelChipMaxActions)) + 10*scale;
}
inline ToolbarSelectionChip MakeToolbarSelectionChip(const ToolbarLayout& l, float scale, float label_width,
                                                     int action_count) {
    ToolbarSelectionChip out;
    // In the narrow tier with no view control left there is no stable dock for
    // the chip: returning it would overlap either pins or the fixed right pair.
    if (l.narrow && l.sort.right <= l.sort.left && l.filter.right <= l.filter.left &&
        l.group.right <= l.group.left) return out;
    // The chip lives between the pinned apps and the view controls. Its right
    // edge is reserved by the row, so showing a wider chip pushes only the apps
    // left; 排序/筛选/分组 stays put. It gives up actions, then its label first.
    float edge = l.chip_edge;
    if (edge <= 0.0f) {
        edge = (l.apps_left > 0.0f ? l.apps_left : l.overflow.left) - 10*scale;
        for (const auto* view : {&l.sort, &l.filter, &l.group})
            if (view->right > view->left && view->left < edge) edge = view->left - 10*scale;
    }
    const float floor_x = l.chip_edge > 0.0f ? l.chip_edge - l.chip_width
        : (l.left_pins_end > 0.0f ? l.left_pins_end : l.create.right) + 13*scale;
    int count = std::clamp(action_count, 0, kSelChipMaxActions);
    const auto width = [&](float label, int n) { return SelectionChipWidth(scale, label, n); };
    if (label_width > 0.0f && edge - width(label_width, count) < floor_x) label_width = 0.0f;
    while (count > 0 && edge - width(label_width, count) < floor_x) --count;
    const float chip_w = width(label_width, count);
    if (edge - chip_w < floor_x) return out;
    const float chip_x = edge - chip_w;
    out.chip = {chip_x, l.create.top, edge, l.create.bottom};
    float x = chip_x + 4*scale;
    if (label_width > 0.0f) {
        out.label = {chip_x + 10*scale, l.create.top, chip_x + 10*scale + label_width, l.create.bottom};
        x = out.label.right + 4*scale + (count > 0 ? 7*scale : 0.0f);   // count | actions
    }
    const auto place = [&](int slot) {
        out.buttons[static_cast<size_t>(slot)] = {x, l.create.top + 2*scale, x + 28*scale, l.create.bottom - 2*scale};
        x += 30*scale;
    };
    for (int i = 0; i < count; ++i) place(i);
    if (count > 0) x += 7*scale;   // room for a divider before pin to / more / clear
    place(kSelChipMore);
    place(kSelChipClear);
    return out;
}

// Trailing "x" of the active group chip (removes grouping).
inline D2D1_RECT_F ToolbarGroupClearRect(const D2D1_RECT_F& chip, float scale) {
    return {chip.right-28*scale,chip.top+5*scale,chip.right-6*scale,chip.bottom-5*scale};
}
}
