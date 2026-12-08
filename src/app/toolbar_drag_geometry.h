#pragma once
#include <algorithm>
#include <cmath>

namespace pulse::app {

// a drop lands in a *gap* of its zone — "in front of the k-th pin", with
// k == count meaning "after the last one" — so the borders between gaps are the
// pin centres, not their edges. These three decisions are pure arithmetic on the
// row's geometry: the drag code and its tests use the same ones, so the places
// where "先收缩再回弹" / the 1 DIP jitter used to come from are covered without a
// window (they used to be reachable only through the UI harness).

// The gap the pointer is over: the first pin whose centre is to its right.
inline int ToolbarGapAt(const float* centre, int count, float pointer_x) {
    for (int k = 0; k < count; ++k)
        if (pointer_x < centre[k]) return k;
    return count;
}

// Holds the gap the drag already had while the pointer is still within `band` of
// a centre it just crossed. Without it a hand resting on a border re-picks the
// neighbouring gap on every mouse move and the two pins trade places at frame
// rate. `held` is -1 when no gap has been picked yet (a fresh zone).
inline int ToolbarGapWithBand(int held, int gap, const float* centre, int count, float pointer_x, float band) {
    if (held < 0 || held == gap || gap >= count || held >= count) return gap;
    const int lo = std::min(held, gap), hi = std::max(held, gap);
    for (int k = lo; k < hi; ++k)
        if (std::fabs(pointer_x - centre[k]) < band) return held;
    return gap;
}

// The slot a pin ends up in after it has been taken out and put into `gap_slot`:
// a gap past its own place asks for one slot less, because removing the pin
// shifted everything right of it one place left.
inline int ToolbarLandingSlot(int index, int gap_slot) {
    return index < gap_slot ? gap_slot - 1 : gap_slot;
}

}  // namespace pulse::app
