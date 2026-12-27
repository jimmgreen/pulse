// The toolbar drag's decisions, without a window.
//
// Everything here used to be reachable only through search_flow_test's
// PULSE_TEST_TOOLBAR_INTERACTION_ONLY run, which needs a real isolated instance
// and does not start on this machine — so the gap semantics, the 7 DIP
// jitter band and the zone lists were covered by hand only. The three decisions
// are pure arithmetic (toolbar_drag_geometry.h) and the writes they feed are
// pure functions (toolbar_tools.h), so they can be checked here.
#include "../app/toolbar_drag_geometry.h"
#include "../app/toolbar_tools.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

int IndexOf(const std::vector<std::wstring>& tools, const std::wstring& id) {
    int slot = 0;
    for (const auto& entry : tools) {
        if (!pulse::app::IsToolbarTool(entry)) continue;
        if (entry == id) return slot;
        ++slot;
    }
    return -1;
}

int SeparatorCount(const std::vector<std::wstring>& tools) {
    int n = 0;
    for (const auto& entry : tools) n += pulse::app::IsToolbarTool(entry) ? 0 : 1;
    return n;
}

}  // namespace

int main() {
    using namespace pulse;
    int failures = 0;
    int cases = 0;
    auto check = [&](bool ok, const char* label) {
        ++cases;
        if (!ok) {
            std::printf("[FAIL] %s\n", label);
            ++failures;
        }
    };

    // ---- gaps: the borders are pin centres, not their edges ----
    const float centre[3] = {100.0f, 134.0f, 168.0f};
    check(app::ToolbarGapAt(centre, 3, 50.0f) == 0, "left of the first centre is gap 0");
    check(app::ToolbarGapAt(centre, 3, 99.9f) == 0, "just left of a centre still picks the gap before it");
    check(app::ToolbarGapAt(centre, 3, 100.0f) == 1, "on the centre the gap is the next one");
    check(app::ToolbarGapAt(centre, 3, 150.0f) == 2, "between two centres picks the gap between them");
    check(app::ToolbarGapAt(centre, 3, 400.0f) == 3, "right of the last centre is the append gap");
    check(app::ToolbarGapAt(centre, 0, 50.0f) == 0, "an empty zone has only the append gap");

    // ---- the 7 DIP band: a pointer resting on a border must not swap pins ----
    check(app::ToolbarGapWithBand(-1, 1, centre, 3, 101.0f, 7.0f) == 1, "a fresh zone takes the gap it points at");
    check(app::ToolbarGapWithBand(0, 1, centre, 3, 101.0f, 7.0f) == 0, "one DIP past a centre holds the old gap");
    check(app::ToolbarGapWithBand(0, 1, centre, 3, 106.9f, 7.0f) == 0, "still inside the band, still held");
    check(app::ToolbarGapWithBand(0, 1, centre, 3, 107.0f, 7.0f) == 1, "clear of the band, the gap moves");
    check(app::ToolbarGapWithBand(1, 2, centre, 3, 134.0f, 7.0f) == 1, "the band looks at the centre the pointer just crossed");
    check(app::ToolbarGapWithBand(2, 0, centre, 3, 60.0f, 7.0f) == 0, "jumping left past every centre takes the new gap");
    check(app::ToolbarGapWithBand(0, 3, centre, 3, 200.0f, 7.0f) == 3, "the append gap is never held by the band");
    check(app::ToolbarGapWithBand(3, 2, centre, 3, 150.0f, 7.0f) == 2, "a stale out-of-range gap does not hold");
    check(app::ToolbarGapWithBand(1, 1, centre, 3, 120.0f, 7.0f) == 1, "an unchanged gap stays put");

    // ---- landing: taking the pin out shifts everything to its right ----
    check(app::ToolbarLandingSlot(2, 5) == 4, "a gap past the pin's place is one slot less");
    check(app::ToolbarLandingSlot(5, 2) == 2, "a gap before the pin's place is taken as it is");
    check(app::ToolbarLandingSlot(3, 3) == 3, "the gap in front of the pin is where it already is");
    check(app::ToolbarLandingSlot(3, 4) == 3, "the gap just behind it is also where it already is");
    check(app::ToolbarLandingSlot(0, 0) == 0, "landing at the very front keeps the pin at the front");

    // ---- the order writes: monotone, idempotent, separators kept ----
    // Real ids: ToolbarToolsOnly drops anything that is not in the catalog, and
    // a dropped entry reads as a separator.
    const std::vector<std::wstring> base{L"cut", L"copy", L"paste", L"rename"};
    for (int start = 0; start < 4; ++start) {
        const std::wstring id = base[static_cast<size_t>(start)];
        // A pointer swept rightwards across the whole zone, a gap at a time.
        std::vector<std::wstring> tools = base;
        int at = start;
        int previous = at;
        for (int gap = start; gap <= 4; ++gap) {
            tools = app::MoveToolbarToolToGap(tools, static_cast<size_t>(at), static_cast<size_t>(gap));
            at = app::ToolbarLandingSlot(at, gap);
            check(at >= previous, "a rightward sweep never lands left of where the pin was");
            check(IndexOf(tools, id) == at, "the pin sits where the landing arithmetic says");
            previous = at;
            // Aiming at the same gap again must be a no-op: this is what stops
            // the row from writing itself back and forth every frame.
            check(app::MoveToolbarToolToGap(tools, static_cast<size_t>(at), static_cast<size_t>(gap)) == tools,
                "landing in the same gap twice changes nothing");
        }
        check(at == 3, "the sweep ends with the pin last");
    }
    {
        // Separators ride along and stay between the same slots.
        const std::vector<std::wstring> grouped{L"cut", L"copy", L"|", L"paste", L"rename"};
        const auto moved = app::MoveToolbarToolToGap(grouped, 0, 4);
        check(SeparatorCount(moved) == SeparatorCount(grouped), "a drop keeps every separator");
        check(IndexOf(moved, L"cut") == 3, "a drop moves only the pin");
        check(IndexOf(moved, L"paste") == 1 && IndexOf(moved, L"rename") == 2, "the pins it passed keep their order");
    }

    // ---- zone lists: one place per pin, and only pins the row holds ----
    {
        const std::vector<std::wstring> tools{L"cut", L"copy", L"paste", L"rename"};
        std::vector<std::wstring> left{L"copy"}, right{L"rename"};
        app::SetToolbarPinZone(left, right, L"paste", app::kToolbarZoneLeft);
        app::NormalizeToolbarZones(tools, left, right);
        check(left == std::vector<std::wstring>{L"copy"}, "joining the default zone takes the pin out of the lists");
        check(!app::ToolbarPinIn(right, L"paste"), "a pin is in at most one zone list");

        app::SetToolbarPinZone(left, right, L"copy", app::kToolbarZoneViewRight);
        app::NormalizeToolbarZones(tools, left, right);
        check(left.empty() && right == std::vector<std::wstring>({L"rename", L"copy"}),
            "a pin that changes zone is removed from the old list");

        // An id the row no longer holds is dropped instead of kept forever.
        std::vector<std::wstring> stale{L"copy", L"gone"}, other{};
        app::NormalizeToolbarZones(tools, stale, other);
        check(stale == std::vector<std::wstring>{L"copy"}, "a list forgets pins the row no longer holds");

        // The mask the drag reads back must follow the list.
        check(app::ToolbarZoneMask(tools, std::vector<std::wstring>{L"copy"}) == 0x2u,
            "the zone mask puts bit i on the pin in slot i");
        check(app::ToolbarZoneMask(tools, std::vector<std::wstring>{L"cut", L"rename"}) == 0x9u,
            "the zone mask handles more than one pin");

        // A picker preview appends an unpinned tool to the visible pin list.
        // Its retained zone entry must mark that appended slot, so the dashed
        // preview lands where re-pinning the tool will put it.
        const std::vector<std::wstring> preview{L"cut", L"copy", L"paste", L"rename"};
        check(app::ToolbarZoneMask(preview, std::vector<std::wstring>{L"rename"}) == 0x8u,
            "an appended preview keeps the zone it will return to when pinned");
    }

    std::printf("[%s] toolbar drag semantics: %d cases, failures=%d\n", failures ? "FAIL" : "PASS", cases, failures);
    return failures ? 1 : 0;
}
