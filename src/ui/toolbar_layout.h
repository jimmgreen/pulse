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
struct ToolbarPinOptions {
    std::array<int,3> view_slots{-1,-1,-1}; // view controls inserted among the first zone's pins
    // bit i is one of the three drop zones of a command pin — the two
    // here are the saved ones; a pin in neither sits in the default zone, the
    // row right of 新建.
    uint64_t view_left_mask = 0;    // bit i: pin i is left of 排序/筛选/分组, packed against the apps
    uint64_t view_right_mask = 0;   // bit i: pin i is right of them, packed against the row's right margin
    int more_slot = -1;         // gap in the view-right zone where 更多 sits (-1: after its pins)
    int app_from = -1;          // index of the first app pin (a short gap goes before it)
    bool drop_mode = false;     // a file drag is over the window: pins also in the narrow tier
    bool far_spare = false;     // a command pin is being dragged: zone 2 keeps a free slot
    float label_width = 0.0f;   // drop mode: "拖到软件上打开" / "固定到工具栏" ahead of the pins
    uint64_t separators = 0;    // bit i: the user's separator before pin i (app::ToolbarSeparatorMask)
    std::array<int, 3> view_order{0, 1, 2}; // sort, filter, group identities
    uint64_t hidden = 0;        // saved slots that must not occupy space or take a hit
};
struct ToolbarLayout {
    std::array<D2D1_RECT_F, 4> navigation{};
    D2D1_RECT_F address{}, search{}, create{};
    D2D1_RECT_F sort{}, filter{}, overflow{};
    D2D1_RECT_F group{};   // "Group" button / active chip (empty when not offered)
    std::array<D2D1_RECT_F, 8> commands{};
    std::array<D2D1_RECT_F, kToolbarPinSlots> pins{};   // pinned commands, then pinned apps
    D2D1_RECT_F pin_label{};   // drop mode only (ToolbarPinOptions::label_width)
    uint64_t pin_dividers = 0; // bit i: a separator is drawn before pins[i] (both pins shown)
    float left_pins_end = 0.0f;     // right edge of the first zone (the create button when empty)
    float near_zone_left = 0.0f;    // where the second zone starts on the row (a drop here is zone 1)
    float view_zone_right = 0.0f;   // right edge of 排序/筛选/分组: past it a drop is zone 2
    float far_pins_left = 0.0f;     // left edge of the third zone's block (更多 included)
    // the slot a dropped pin would take in each zone (0 right of 新建,
    // 1 left of the views, 2 right of them). The zone's first free slot, so an
    // empty zone still has one to show as the drop target.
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

inline float SelectionChipSpan(float scale, float label_width, int n);

// search_min_dip widens the search field while a search is active or being
// edited, borrowing from the address bar but leaving it at least 120 DIP.
inline ToolbarLayout MakeToolbarLayout(float width, float scale, float top, float margin, float create_width,
                                      float left, float filter_expand = 0.0f, float search_min_dip = 0.0f,
                                      float group_width = 0.0f, float sort_width = 0.0f,
                                      float filter_width = 0.0f, int pin_count = 0,
                                      float selection_span = 0.0f, const ToolbarPinOptions& pin_options = {},
                                      bool can_forward = true) {
    ToolbarLayout out;
    const float available = width - left;
    const auto navigation = MakeResponsiveNavigation(width, left, top, margin, scale, can_forward, search_min_dip);
    out.navigation = navigation.navigation;
    out.address = navigation.address;
    out.search = navigation.search;
    out.address_text = navigation.address_text;
    out.navigation_tier = navigation.tier;
    out.refresh_inside = navigation.refresh_inside;
    out.merged_search = navigation.merged;
    const bool overflow = available < 540*scale;
    float x = left + margin;
    out.create = {left+margin,top+50*scale,left+margin+create_width,top+82*scale};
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
    const float row_right = width - margin;
    out.overflow = {row_right-32*scale,top+50*scale,row_right,top+82*scale};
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
    const int far_more = pin_options.more_slot < 0 ? far_count
        : std::clamp(pin_options.more_slot, 0, far_count);
    // The zone's row: its pins in order, 更多 at the gap (entry far_more).
    const auto far_entry_pin = [&](int entry) {
        return entry == far_more ? -1 : far_pins[static_cast<size_t>(entry < far_more ? entry : entry - 1)];
    };
    std::array<bool, kToolbarPinSlots + 1> far_keep{};
    float far_span = 0.0f;
    {
        const bool any = zones_shown && !drop_mode;
        for (int e = 0; e <= far_count; ++e) far_keep[static_cast<size_t>(e)] = any || far_entry_pin(e) < 0;
        const auto span_of_kept = [&] {
            float w = 0.0f;
            int n = 0;
            for (int e = 0; e <= far_count; ++e) {
                if (!far_keep[static_cast<size_t>(e)]) continue;
                if (n > 0) {
                    const int p = far_entry_pin(e);
                    w += 34.0f*scale + (p >= 0 && (pin_options.separators >> p & 1) ? 9.0f*scale : 0.0f);
                }
                ++n;
            }
            return n == 0 ? 0.0f : w + 30.0f*scale;
        };
        far_span = span_of_kept();
        const float far_floor = out.create.right + 13.0f*scale + view_min;
        while (any && row_right - 8.0f*scale - far_span < far_floor) {
            int drop = -1;
            for (int e = 0; e <= far_count; ++e)
                if (far_keep[static_cast<size_t>(e)] && far_entry_pin(e) >= 0) { drop = e; break; }
            if (drop < 0) break;
            far_keep[static_cast<size_t>(drop)] = false;
            far_span = span_of_kept();
        }
        // 更多 alone still fits: it is the fold target, never dropped.
        if (far_span <= 0.0f) far_span = 30.0f*scale;
    }
    if (zones_shown && !drop_mode) view_end = row_right - far_span - 8.0f*scale;
    // while a command pin is in the air an empty zone 2 needs a slot that
    // is not 更多 (dropping on 更多 is "let go and it leaves"), so the view
    // group stops one slot short of it and the row shows the pin a place.
    const bool far_spare = pin_options.far_spare && far_count == 0 && zones_shown && !drop_mode;
    if (far_spare) view_end -= 38.0f*scale;
    // the selection chip and the app group dock left of the view controls;
    // zone 0 keeps whatever the two leave. Both are reserved up front so the
    // first zone folds before it runs under them.
    const float chip_w = chip_span > 0.0f && !overflow ? std::max(0.0f, chip_span - 23.0f*scale) : 0.0f;
    float app_span = 0.0f;
    if (!drop_mode && apps_from > 0 && apps_from < pin_total) {
        int n = 0;
        for (int i = apps_from; i < pin_total; ++i) {
            if (pin_options.hidden >> i & 1) continue;
            app_span += n == 0 ? 30.0f*scale
                : 34.0f*scale + ((pin_options.separators >> i & 1) ? 9.0f*scale : 0.0f);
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
            const float all = pin_options.label_width + 4*scale + static_cast<float>(count)*34*scale;
            if (px+all+8*scale+view_min <= view_end) {
                out.pin_label = {px,top+50*scale,px+pin_options.label_width,top+82*scale};
                px = out.pin_label.right + 4*scale;
                left_end = px + 4*scale;
            }
        }
        auto insert_views = [&](int slot) {
            for(int view:pin_options.view_order) {
                if(view<0 || view>=3 || !left_view[view] || std::min(pin_options.view_slots[view],count)!=slot)continue;
                const float w=left_width[view];
                if(px+w+8*scale+view_min+reserved>view_end)continue;
                left_rects[view]={px,top+50*scale,px+w,top+82*scale};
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
            const float lead = (placed_pin && gap && i == pin_options.app_from) || divider ? 9*scale : 0.0f;
            if (px+lead+30*scale+8*scale+view_min+reserved > view_end) break;
            px += lead;
            if (divider) out.pin_dividers |= uint64_t{1} << i;
            out.pins[i] = {px,top+50*scale,px+30*scale,top+82*scale};
            placed_pin = true;
            pending_divider = false;
            px += 34*scale;
            left_end = px + 8*scale;
        }
        if (!drop_mode) insert_views(apps_from);
        insert_views(count);
        // The zone's next free slot: where a pin let go past the last one lands.
        out.zone_slots[0] = {px, top+50*scale, px+30*scale, top+82*scale};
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
        *rects[index] = {x, top+50*scale, x+w, top+82*scale};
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
                : 34.0f*scale + ((pin_options.separators >> i & 1) ? 9.0f*scale : 0.0f);
            if (span + step + 30.0f*scale > dock_right - floor_x) break;
            span += step;
            ++take;
        }
        if (take > 0) {
            out.apps_left = dock_right - (span + 30.0f*scale);
            float ax = out.apps_left;
            int placed_apps = 0;
            for (int i = apps_from; i < pin_total && placed_apps < take; ++i) {
                if (pin_options.hidden >> i & 1) continue;
                if (placed_apps > 0) {
                    const bool divider = pin_options.separators >> i & 1;
                    ax += 34.0f*scale + (divider ? 9.0f*scale : 0.0f);
                    if (divider) out.pin_dividers |= uint64_t{1} << i;
                }
                out.pins[i] = {ax, top+50*scale, ax+30*scale, top+82*scale};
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
                : 34.0f*scale + ((pin_options.separators >> i & 1) ? 9.0f*scale : 0.0f);
            if (span + step + 30.0f*scale > avail) break;
            span += step;
            ++take;
        }
        if (take > 0) {
            out.near_zone_left = near_right - (span + 30.0f*scale);
            out.zone_slots[1] = {out.near_zone_left, top+50*scale,
                                 out.near_zone_left+30.0f*scale, top+82*scale};
            float nx = out.near_zone_left;
            int placed_near = 0;
            for (int i = 0; i < pin_total && placed_near < take; ++i) {
                if (!(near_mask >> i & 1) || (pin_options.hidden >> i & 1)) continue;
                if (placed_near > 0) {
                    const bool divider = pin_options.separators >> i & 1;
                    nx += 34.0f*scale + (divider ? 9.0f*scale : 0.0f);
                    if (divider) out.pin_dividers |= uint64_t{1} << i;
                }
                out.pins[i] = {nx, top+50*scale, nx+30*scale, top+82*scale};
                ++placed_near;
            }
        } else {
            // Nothing pinned here yet: its first slot sits against the apps
            // (the chip / the views), so a drop there has a place to show.
            const float nx = std::max(floor_x, near_right - 30.0f*scale);
            out.zone_slots[1] = {nx, top+50*scale, nx+30.0f*scale, top+82*scale};
        }
        // Zone 2, packed against the row's right margin (更多 is one of its slots).
        float fx = row_right - far_span;
        out.far_pins_left = fx;
        // Its first free slot: the leftmost entry, except that an empty zone 2
        // keeps it left of 更多 instead of on top of it (see far_spare).
        const float spare = far_spare ? 38.0f*scale : 0.0f;
        out.zone_slots[2] = {fx - spare, top+50*scale, fx - spare + 30*scale, top+82*scale};
        int n = 0;
        for (int e = 0; e <= far_count; ++e) {
            if (!far_keep[static_cast<size_t>(e)]) continue;
            const int p = far_entry_pin(e);
            if (n > 0) {
                const bool divider = p >= 0 && (pin_options.separators >> p & 1);
                fx += 34.0f*scale + (divider ? 9.0f*scale : 0.0f);
                if (divider) out.pin_dividers |= uint64_t{1} << p;
            }
            const D2D1_RECT_F slot{fx, top+50*scale, fx+30*scale, top+82*scale};
            if (p < 0) out.overflow = slot;
            else out.pins[static_cast<size_t>(p)] = slot;
            ++n;
        }
    }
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