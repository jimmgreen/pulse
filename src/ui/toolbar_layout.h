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
    // bit i is one of the three drop zones of a command pin — the two
    // here are the saved ones; a pin in neither sits in the default zone, the
    // row right of 新建.
    uint64_t view_left_mask = 0;    // bit i: pin i is left of 排序/筛选/分组, packed against the apps
    uint64_t view_right_mask = 0;   // bit i: pin i is right of them, packed against the row's right margin
    // 更多 is a pin like the rest (toolbar_tools' kToolbarMoreId), so it is
    // placed, drawn, dragged and hidden by the same code as everything else.
    // more_pin names it: the row's fold entry is that pin's cell. With no pin
    // to name (legacy rows, the tests) and more_shown set, the entry is a
    // nameless extra cell at the end of the last zone, as it used to be.
    int more_pin = -1;
    bool more_shown = true;
    int app_from = -1;          // index of the first app pin (a short gap goes before it)
    bool drop_mode = false;     // a file drag is over the window: pins also in the narrow tier
    float label_width = 0.0f;   // drop mode: "拖到软件上打开" / "固定到工具栏" ahead of the pins
    uint64_t separators = 0;    // bit i: the user's separator before pin i (app::ToolbarSeparatorMask)
    std::array<int, 3> view_order{0, 1, 2}; // sort, filter, group identities
    uint64_t hidden = 0;        // saved slots that must not occupy space or take a hit
};
struct ToolbarLayout {
    std::array<D2D1_RECT_F, 4> navigation{};
    D2D1_RECT_F address{}, search{}, create{};
    D2D1_RECT_F sort{}, filter{}, overflow{};
    // whether the row has a fold entry at all (the 更多 pin is on the
    // row, or a nameless cell stands for it). Off: the icon is hidden, and
    // what does not fit is only in 自定义工具栏. overflow_pin names the pin that
    // draws the entry itself (-1: a nameless cell, drawn as the fold button).
    bool overflow_shown = false;
    int overflow_pin = -1;
    D2D1_RECT_F group{};   // "Group" button / active chip (empty when not offered)
    std::array<D2D1_RECT_F, 8> commands{};
    std::array<D2D1_RECT_F, kToolbarPinSlots> pins{};   // pinned commands, then pinned apps
    D2D1_RECT_F pin_label{};   // drop mode only (ToolbarPinOptions::label_width)
    uint64_t pin_dividers = 0; // bit i: a separator is drawn before pins[i] (both pins shown)
    float left_pins_end = 0.0f;     // right edge of the first zone (the create button when empty)
    float near_zone_left = 0.0f;    // where the second zone starts on the row (a drop here is zone 1)
    float view_zone_right = 0.0f;   // right edge of 排序/筛选/分组: past it a drop is zone 2
    // where each zone's block begins — [0] the free slot past the first
    // zone's last pin, [1] the middle zone's leftmost slot; ui::MakeToolbarDropArea
    // reads those two to know where a drop lands. [2] is aimed at by the drag
    // tests only: the dashed target is the pin's own cell, so nothing
    // is drawn from it.
    std::array<D2D1_RECT_F, 3> zone_slots{};
    float apps_left = 0.0f;         // left edge of the docked app group (0: none)
    float chip_edge = 0.0f;         // the selection chip's right edge (0: no chip)
    float chip_width = 0.0f;        // the width the row reserved for it
    bool narrow = false;       // the narrow tier: every pin waits in More
    D2D1_RECT_F address_text{};
    NavigationTier navigation_tier = NavigationTier::Full;
    bool refresh_inside = false;
    bool merged_search = false;
    D2D1_RECT_F tab_list{};    // 标签页 off: the tab switcher in the title bar
};

// the two places a dragged command pin can be let go — the block of
// icons right of 新建 and the block that starts at the row's docked icons — each
// one icon wider than the icons it holds. The long empty stretch between the
// two blocks is not a drop area: the pointer changes side only when it reaches
// the other block, so the row never re-flows while the pin crosses the middle
// and there is no seam inside the void to bounce on.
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
    // The right block starts at the docked cluster's leftmost icon: the middle
    // zone's first icon when it has any, the free slot against the app group
    // when it has none. One icon to its left is still part of the block.
    float block_left = layout.zone_slots[1].left > 0.0f ? layout.zone_slots[1].left
        : layout.apps_left > 0.0f ? layout.apps_left : area.views_left;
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
                                      bool can_forward = true, float command_top_offset = 0.0f,
                                      float command_left = -1.0f, float navigation_top_offset = 0.0f,
                                      float command_right = -1.0f) {
    ToolbarLayout out;
    // 地址行仍从 left 算起；命令行按钮单独用 command_left 内收。
    // command_left < 0 时与 left 相同（内嵌宿主、测试的老调用）。
    const float cmd_left = command_left < 0.0f ? left : command_left;
    // 命令行排进标题栏时右缘只到窗口按钮之前；地址行仍按整窗宽。
    const float cmd_right = command_right < 0.0f ? width : command_right;
    // 地址行与命令行可各自排在任意上下位置，两个偏移分别给出。
    const float cmd = top + command_top_offset;
    const float nav = top + navigation_top_offset;
    const float available = cmd_right - cmd_left;
    const auto navigation = MakeResponsiveNavigation(width, left, nav, margin, scale, can_forward, search_min_dip);
    out.navigation = navigation.navigation;
    out.address = navigation.address;
    out.search = navigation.search;
    out.address_text = navigation.address_text;
    out.navigation_tier = navigation.tier;
    out.refresh_inside = navigation.refresh_inside;
    out.merged_search = navigation.merged;
    const bool overflow = available < 540*scale;
    float x = cmd_left + margin;
    out.create = {cmd_left+margin,cmd+50*scale,cmd_left+margin+create_width,cmd+82*scale};
    out.narrow = overflow;
    // Toolbar picker T3d: cut .. delete and split / details / columns are
    // tools like any other now (toolbar_tools), drawn as pins; `commands`
    // stays empty.
    x = out.create.right;
    // Left cluster ends here: 新建 + file commands ("act on files"), plus the
    // pinned commands placed below.
    float left_end = x + 8*scale;
    // 更多 is always there (prototype note 5). It is a slot of the row's last
    // zone, so this rect is only the fallback: the row's right end, used when no
    // zone is laid out.
    const float row_right = cmd_right - margin;
    out.overflow = {row_right-32*scale,cmd+50*scale,row_right,cmd+82*scale};
    float view_end = out.overflow.left-8*scale;
    // three drop zones for the command pins, left to right — 0 the row
    // right of 新建 (it flows rightwards), 1 the space left of 排序/筛选/分组
    // (it packs rightwards against the pinned apps), 2 the space right of them
    // (it packs leftwards against 更多 and the row's right margin). Zone 0 is
    // the default; the other two are placed once the row's right end and the
    // view group's edges are known.
    const int pin_total = std::min(pin_count, kToolbarPinSlots);
    const uint64_t near_mask = pin_options.view_left_mask;
    const uint64_t far_mask = pin_options.view_right_mask;
    const bool drop_mode = pin_options.drop_mode;
    const bool zones_shown = !overflow || drop_mode;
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
    // Pinned commands and apps (自定义工具栏): the rest wait in the More menu,
    // and all of them in the narrow tier. While files are dragged over the
    // window the toolbar holds drop targets only (the caller passes the apps
    // alone): they show in the narrow tier too, after a label when it fits
    // together with every one of them.
    const int apps_from = (pin_options.app_from > 0 && pin_options.app_from < pin_total)
        ? pin_options.app_from : pin_total;
    // Zone 2 first: it owns the row's right end, so the view group stops left
    // of it. Its pins keep the toolbar order, with 更多 at its saved gap. When
    // the row is too narrow the pins by the view group fold into More first,
    // so the ones by the margin never move.
    std::array<int, kToolbarPinSlots> far_pins{};
    int far_count = 0;
    for (int i = 0; i < pin_total; ++i)
        if ((far_mask >> i & 1) && !(pin_options.hidden >> i & 1))
            far_pins[static_cast<size_t>(far_count++)] = i;
    // the fold entry is the 更多 pin itself when the caller names it. Only
    // without a pin (legacy rows, the tests) is it a nameless extra cell at the
    // end of the row — and only while it is wanted: a hidden 更多 leaves the row
    // nothing to fold into, so what does not fit stays in 自定义工具栏.
    const bool fold_cell = pin_options.more_pin < 0 && pin_options.more_shown;
    const int fold_entry = fold_cell ? far_count : -1;
    // The entry domain: far_count pins, plus the nameless cell when there is
    // one. Without it the row has exactly far_count entries — the loop below
    // must not walk a spurious extra one (it reads past the pins).
    const int far_last = fold_entry >= 0 ? far_count : far_count - 1;
    // The zone's row: its pins in order. A nameless fold cell (legacy rows) is
    // an extra entry at fold_entry; with 更多 as a pin (fold_entry -1) the
    // entries are the pins themselves, no shift.
    const auto far_entry_pin = [&](int entry) {
        if (entry == fold_entry) return -1;
        const int i = fold_entry >= 0 && entry > fold_entry ? entry - 1 : entry;
        return far_pins[static_cast<size_t>(i)];
    };
    std::array<bool, kToolbarPinSlots + 1> far_keep{};
    float far_span = 0.0f;
    {
        const bool any = zones_shown && !drop_mode;
        for (int e = 0; e <= far_last; ++e) far_keep[static_cast<size_t>(e)] = any || far_entry_pin(e) < 0;
        const auto span_of_kept = [&] {
            float w = 0.0f;
            int n = 0;
            for (int e = 0; e <= far_last; ++e) {
                if (!far_keep[static_cast<size_t>(e)]) continue;
                if (n > 0) {
                    const int p = far_entry_pin(e);
                    w += kPinStep*scale + (p >= 0 && (pin_options.separators >> p & 1) ? kPinDivider*scale : 0.0f);
                }
                ++n;
            }
            return n == 0 ? 0.0f : w + kPinIcon*scale;
        };
        far_span = span_of_kept();
        const float far_floor = out.create.right + 13.0f*scale + view_min;
        while (any && row_right - 8.0f*scale - far_span < far_floor) {
            int drop = -1;
            for (int e = 0; e <= far_last; ++e)
                if (far_keep[static_cast<size_t>(e)] && far_entry_pin(e) >= 0) { drop = e; break; }
            if (drop < 0) break;
            far_keep[static_cast<size_t>(drop)] = false;
            far_span = span_of_kept();
        }
        // A nameless 更多 alone still fits: it is the fold target, never dropped.
        if (fold_cell && far_span <= 0.0f) far_span = kPinIcon*scale;
    }
    if (zones_shown && !drop_mode) view_end = row_right - far_span - 8.0f*scale;
    // the selection chip and the app group dock left of the view controls;
    // zone 0 keeps whatever the two leave. Both are reserved up front so the
    // first zone folds before it runs under them.
    const float chip_w = chip_span > 0.0f && !overflow ? std::max(0.0f, chip_span - 23.0f*scale) : 0.0f;
    float app_span = 0.0f;
    if (!drop_mode && apps_from > 0 && apps_from < pin_total) {
        int n = 0;
        for (int i = apps_from; i < pin_total; ++i) {
            if (pin_options.hidden >> i & 1) continue;
            app_span += n == 0 ? kPinIcon*scale
                : kPinStep*scale + ((pin_options.separators >> i & 1) ? kPinDivider*scale : 0.0f);
            ++n;
        }
    }
    const float reserved = (chip_w > 0.0f ? chip_w + 8.0f*scale : 0.0f) +
                           (app_span > 0.0f ? app_span + 8.0f*scale : 0.0f);
    if ((!overflow || drop_mode) && (pin_count > 0 || left_view[0] || left_view[1] || left_view[2] || (drop_mode && pin_options.label_width > 0.0f))) {
        const int count = std::min(pin_count, kToolbarPinSlots);
        const bool gap = pin_options.app_from > 0 && pin_options.app_from < count;
        float px = x + 13.0f*scale;   // 13 DIP after 新建 (a divider at 6), like the selection chip
        if (drop_mode && pin_options.label_width > 0.0f) {
            const float all = pin_options.label_width + 4*scale + static_cast<float>(count)*kPinStep*scale;
            if (px+all+8*scale+view_min <= view_end) {
                out.pin_label = {px,cmd+50*scale,px+pin_options.label_width,cmd+82*scale};
                px = out.pin_label.right + 4*scale;
                left_end = px + 4*scale;
            }
        }
        auto insert_views = [&](int slot) {
            for(int view:pin_options.view_order) {
                if(view<0 || view>=3 || !left_view[view] || std::min(pin_options.view_slots[view],count)!=slot)continue;
                const float w=left_width[view];
                if(px+w+8*scale+view_min+reserved>view_end)continue;
                left_rects[view]={px,cmd+50*scale,px+w,cmd+82*scale};
                px+=w+6*scale;left_end=px+8*scale;
            }
        };
        bool pending_divider = false;
        bool placed_pin = false;
        for (int i=0;i<count;++i) {
            if (i >= apps_from && !drop_mode) break;
            insert_views(i);
            pending_divider |= i > 0 && (pin_options.separators >> i & 1);
            if (pin_options.hidden >> i & 1) continue;
            // The other two zones are laid out after the view group.
            if ((near_mask >> i & 1) || (far_mask >> i & 1)) { pending_divider = false; continue; }
            // The user's separators take the same 9 DIP as the gap before the apps.
            const bool divider = placed_pin && pending_divider;
            const float lead = (placed_pin && gap && i == pin_options.app_from) || divider ? kPinDivider*scale : 0.0f;
            if (px+lead+kPinIcon*scale+8*scale+view_min+reserved > view_end) break;
            px += lead;
            if (divider) out.pin_dividers |= uint64_t{1} << i;
            out.pins[i] = {px,cmd+50*scale,px+kPinIcon*scale,cmd+82*scale};
            placed_pin = true;
            pending_divider = false;
            px += kPinStep*scale;
            left_end = px + 8*scale;
        }
        if (!drop_mode) insert_views(apps_from);
        insert_views(count);
        // The zone's next free slot: where a pin let go past the last one lands.
        out.zone_slots[0] = {px, cmd+50*scale, px+kPinIcon*scale, cmd+82*scale};
    }
    // Where the first zone ends: the first pin outside it starts here.
    out.left_pins_end = left_end > 0.0f ? left_end - 8.0f * scale : 0.0f;
    // sort_width: measured "icon + label + chevron" width (0 = legacy 88 DIP).
    float sort_w = !sort_shown ? 0.0f
        : available >= 700*scale ? (sort_width > 0.0f ? sort_width : 88*scale) : 32*scale;
    // filter_width: measured "icon + label" width (0 = legacy 88 DIP); kept above the
    // 60 DIP icon-only threshold. Expanding grows the field to the left.
    float filter_base = !filter_shown ? 0.0f : available >= 700*scale
        ? (filter_width > 0.0f ? (filter_width <= 32*scale ? filter_width : std::max(filter_width, 64*scale))
                               : 88*scale) : 32*scale;
    float group_w = group_width;
    // While something is selected the selection chip (prototype note 4) keeps
    // its place before the view labels: they fold to icons first so the chip
    // keeps its quick actions. The chip itself shrinks into whatever is left.
    const float room = view_end - left_end - reserved;
    // The shown buttons with 6 DIP between them (all three: sort+6+filter+6+group).
    auto block_of = [&](float filter) {
        const int n = (sort_shown ? 1 : 0) + (filter_shown ? 1 : 0) + (group_w > 0.0f ? 1 : 0);
        return (sort_shown ? sort_w : 0.0f) + (filter_shown ? filter : 0.0f) + (group_w > 0.0f ? group_w : 0.0f) +
               (n > 1 ? static_cast<float>(n-1)*6*scale : 0.0f);
    };
    // Priority collapse when the labels do not fit: icon-only sort / filter
    // first, then a narrower group chip (never below its icon).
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
    // Still too narrow to right-align: start right after the left cluster instead.
    x = std::max(left_end, view_end-block_of(filter_w));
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
        *rects[index] = {x, cmd+50*scale, x+w, cmd+82*scale};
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
    // the chip sits between the app group and the view controls, so
    // 排序 never moves; a wider chip pushes the app group left. The app group
    // docks against the chip (of the controls when nothing is selected).
    float dock_right = cluster_left - 8.0f*scale;
    if (chip_w > 0.0f) {
        out.chip_edge = dock_right;
        out.chip_width = chip_w;
        dock_right -= chip_w + 8.0f*scale;
    }
    if (app_span > 0.0f) {
        const float floor_x = out.left_pins_end + 8.0f*scale;
        float span = 0.0f;
        int take = 0;
        for (int i = apps_from; i < pin_total; ++i) {
            if (pin_options.hidden >> i & 1) continue;
            const float step = take == 0 ? 0.0f
                : kPinStep*scale + ((pin_options.separators >> i & 1) ? kPinDivider*scale : 0.0f);
            if (span + step + kPinIcon*scale > dock_right - floor_x) break;
            span += step;
            ++take;
        }
        if (take > 0) {
            out.apps_left = dock_right - (span + kPinIcon*scale);
            float ax = out.apps_left;
            int placed_apps = 0;
            for (int i = apps_from; i < pin_total && placed_apps < take; ++i) {
                if (pin_options.hidden >> i & 1) continue;
                if (placed_apps > 0) {
                    const bool divider = pin_options.separators >> i & 1;
                    ax += kPinStep*scale + (divider ? kPinDivider*scale : 0.0f);
                    if (divider) out.pin_dividers |= uint64_t{1} << i;
                }
                out.pins[i] = {ax, cmd+50*scale, ax+kPinIcon*scale, cmd+82*scale};
                ++placed_apps;
            }
        }
    }
    // Zone 1: packed rightwards against the apps (the chip, the view controls),
    // so its row order is the toolbar order and its left end is what zone 0 has
    // to stop at. Pins that do not fit wait in More.
    const float near_right = out.apps_left > 0.0f ? out.apps_left - 8.0f*scale : dock_right;
    // A drop right of this line joins zone 1; when nothing is pinned there yet
    // the free row splits in half, so both of its zones stay reachable.
    out.near_zone_left = (out.left_pins_end + near_right) * 0.5f;
    if (zones_shown && !drop_mode) {
        const float floor_x = out.left_pins_end + 8.0f*scale;
        const float avail = near_right - floor_x;
        float span = 0.0f;
        int take = 0;
        for (int i = 0; i < pin_total && i < apps_from; ++i) {
            if (!(near_mask >> i & 1) || (pin_options.hidden >> i & 1)) continue;
            const float step = take == 0 ? 0.0f
                : kPinStep*scale + ((pin_options.separators >> i & 1) ? kPinDivider*scale : 0.0f);
            if (span + step + kPinIcon*scale > avail) break;
            span += step;
            ++take;
        }
        if (take > 0) {
            out.near_zone_left = near_right - (span + kPinIcon*scale);
            out.zone_slots[1] = {out.near_zone_left, cmd+50*scale,
                                 out.near_zone_left+kPinIcon*scale, cmd+82*scale};
            float nx = out.near_zone_left;
            int placed_near = 0;
            for (int i = 0; i < pin_total && placed_near < take; ++i) {
                if (!(near_mask >> i & 1) || (pin_options.hidden >> i & 1)) continue;
                if (placed_near > 0) {
                    const bool divider = pin_options.separators >> i & 1;
                    nx += kPinStep*scale + (divider ? kPinDivider*scale : 0.0f);
                    if (divider) out.pin_dividers |= uint64_t{1} << i;
                }
                out.pins[i] = {nx, cmd+50*scale, nx+kPinIcon*scale, cmd+82*scale};
                ++placed_near;
            }
        } else {
            // Nothing pinned here yet: its first slot sits against the apps
            // (the chip / the views), so a drop there has a place to show.
            const float nx = std::max(floor_x, near_right - kPinIcon*scale);
            out.zone_slots[1] = {nx, cmd+50*scale, nx+kPinIcon*scale, cmd+82*scale};
        }
        // Zone 2, packed against the row's right margin (更多 is one of its slots).
        float fx = row_right - far_span;
        // The drag tests aim here to join the zone beside 更多. It costs the row
        // nothing: an empty zone has no entry yet, so the place is the cell left
        // of 更多 — a coordinate, not a reservation.
        bool far_has_pin = false;
        for (int e = 0; e <= far_last && !far_has_pin; ++e)
            far_has_pin = far_keep[static_cast<size_t>(e)] && far_entry_pin(e) >= 0;
        const float spare = far_has_pin ? 0.0f : kPinStep*scale;
        out.zone_slots[2] = {fx - spare, cmd+50*scale, fx - spare + kPinIcon*scale, cmd+82*scale};
        int n = 0;
        for (int e = 0; e <= far_last; ++e) {
            if (!far_keep[static_cast<size_t>(e)]) continue;
            const int p = far_entry_pin(e);
            if (n > 0) {
                const bool divider = p >= 0 && (pin_options.separators >> p & 1);
                fx += kPinStep*scale + (divider ? kPinDivider*scale : 0.0f);
                if (divider) out.pin_dividers |= uint64_t{1} << p;
            }
            const D2D1_RECT_F slot{fx, cmd+50*scale, fx+kPinIcon*scale, cmd+82*scale};
            if (p < 0) out.overflow = slot;
            else out.pins[static_cast<size_t>(p)] = slot;
            ++n;
        }
    }
    // 更多 stands where its pin stands. The row folds into it — so a pin
    // that had no room this time (the narrow tier, a file drag, a row too tight)
    // keeps the entry: it would otherwise lose the only way into what it folded.
    if (pin_options.more_pin >= 0 && pin_options.more_pin < pin_total) {
        if ((!zones_shown || drop_mode) && pin_options.more_shown &&
            !(pin_options.hidden >> pin_options.more_pin & 1))
            out.pins[static_cast<size_t>(pin_options.more_pin)] =
                {row_right - kPinIcon*scale, cmd+50*scale, row_right, cmd+82*scale};
        out.overflow = out.pins[static_cast<size_t>(pin_options.more_pin)];
        if (out.overflow.right > out.overflow.left) out.overflow_pin = pin_options.more_pin;
    }
    out.overflow_shown = pin_options.more_shown && out.overflow.right > out.overflow.left;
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
    bool enabled = true;
    bool checked = false; // toolbar toggle tools: the setting is on
    bool situational = false; // offered because of the moment (split, two folders, ...): accent underline
    int badge_count = 0;
    bool visible = true; // a hidden toolbar pin preserves its saved slot, not its geometry
};
// Four parts (toolbar redesign §5): the count (a click opens the selection
// menu), up to 2 situational actions, up to 4 of the user's actions, then
// 固定到…, more and clear.
constexpr int kSelChipSituational = 2;
constexpr int kSelChipCommon = 4;
constexpr int kSelChipMaxActions = kSelChipSituational + kSelChipCommon;
constexpr int kSelChipPin = kSelChipMaxActions;
constexpr int kSelChipMore = kSelChipMaxActions + 1;
constexpr int kSelChipClear = kSelChipMaxActions + 2;
constexpr int kSelChipSlots = kSelChipMaxActions + 3;
constexpr int kSelChipLabel = kSelChipSlots;   // hit index of the count
struct ToolbarSelectionChip {
    D2D1_RECT_F chip{}, label{};
    std::array<D2D1_RECT_F, kSelChipSlots> buttons{};   // quick actions, pin to, more, clear
};
// Chip width with `n` quick actions (label_width 0 = no label).
inline float SelectionChipWidth(float scale, float label_width, int n) {
    const float buttons = static_cast<float>((n + 3)*30 - 2)*scale + (n > 0 ? 7*scale : 0.0f);
    return (label_width > 0.0f ? 10*scale + label_width + 4*scale : 4*scale) + buttons + 4*scale;
}
// Room the chip asks of the toolbar row: the 13 DIP lead (divider) and the
// 10 DIP gap before the view group included.
inline float SelectionChipSpan(float scale, float label_width, int n) {
    return 13*scale + SelectionChipWidth(scale, label_width, std::clamp(n, 0, kSelChipMaxActions)) + 10*scale;
}
inline ToolbarSelectionChip MakeToolbarSelectionChip(const ToolbarLayout& l, float scale, float label_width,
                                                     int action_count) {
    ToolbarSelectionChip out;
    // the chip belongs between the app group and 排序/筛选/分组 — its
    // right edge is the one the row reserved (layout.chip_edge), so a wider
    // chip pushes the apps left and 排序 never moves. It shrinks its actions,
    // then its label, before it moves at all.
    float edge = l.chip_edge;
    if (edge <= 0.0f) {
        edge = (l.apps_left > 0.0f ? l.apps_left : l.overflow.left) - 10*scale;
        // Never over a view control: a moved control can start left of the edge.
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
        x = out.label.right + 4*scale;
    }
    const auto place = [&](int slot) {
        out.buttons[static_cast<size_t>(slot)] = {x, l.create.top + 2*scale, x + 28*scale, l.create.bottom - 2*scale};
        x += 30*scale;
    };
    for (int i = 0; i < count; ++i) place(i);
    if (count > 0) x += 7*scale;   // room for a divider before pin to / more / clear
    place(kSelChipPin);
    place(kSelChipMore);
    place(kSelChipClear);
    return out;
}

// Trailing "x" of the active group chip (removes grouping).
inline D2D1_RECT_F ToolbarGroupClearRect(const D2D1_RECT_F& chip, float scale) {
    return {chip.right-28*scale,chip.top+5*scale,chip.right-6*scale,chip.bottom-5*scale};
}
}