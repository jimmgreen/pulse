// 程序坞显示在: which screen the Dock sits on, the edge strip, 跟随's wait, the test split and the settings string.
#include "host/live/dock_displays.h"
#include "ipc/widget_prefs.h"

#include <cstdio>

namespace live = pulse::desktop::live;
namespace pd = pulse::desktop;

static int g_total = 0, g_fail = 0;
static void Check(bool ok, const char* what) {
    ++g_total;
    if (!ok) {
        ++g_fail;
        std::printf("FAIL %s\n", what);
    }
}

static live::DockDisplay Disp(const wchar_t* id, LONG l, LONG t, LONG r, LONG b, bool primary) {
    live::DockDisplay d;
    d.id = id;
    d.bounds = {l, t, r, b};
    d.work = {l, t, r, b - 48};
    d.primary = primary;
    return d;
}

int main() {
    // A secondary screen on the left, the primary in the middle, one more on the right (as Windows lists them,
    // primary first).
    const std::vector<live::DockDisplay> three = {
        Disp(L"\\\\?\\display#primary", 0, 0, 3840, 2160, true),
        Disp(L"\\\\?\\display#left", -1920, 0, 0, 1080, false),
        Disp(L"\\\\?\\display#right", 3840, 0, 5760, 1080, false),
    };

    Check(live::PrimaryDockDisplay(three) == 0, "primary found");
    Check(live::PrimaryDockDisplay({}) == -1, "no screens: no primary");
    Check(live::FindDockDisplay(three, L"\\\\?\\DISPLAY#RIGHT") == 2, "ids match without case");
    Check(live::FindDockDisplay(three, L"") == -1, "an empty id matches nothing");
    Check(live::FindDockDisplay(three, L"\\\\?\\display#gone") == -1, "an unplugged screen is not found");

    // Which screen it sits on.
    Check(live::ResolveDockDisplay(three, live::kDockDisplayPrimary, L"\\\\?\\display#right", L"\\\\?\\display#left") == 0,
          "仅主屏 ignores both ids");
    Check(live::ResolveDockDisplay(three, live::kDockDisplayFixed, L"\\\\?\\display#right", L"") == 2, "固定 takes the chosen screen");
    Check(live::ResolveDockDisplay(three, live::kDockDisplayFixed, L"\\\\?\\display#gone", L"") == 0,
          "固定 to an unplugged screen falls back to the primary");
    Check(live::ResolveDockDisplay(three, live::kDockDisplayFollow, L"\\\\?\\display#right", L"\\\\?\\display#left") == 1,
          "跟随 takes the summoned screen, not the fixed one");
    Check(live::ResolveDockDisplay(three, live::kDockDisplayFollow, L"", L"") == 0, "跟随 starts on the primary");
    Check(live::ResolveDockDisplay(three, live::kDockDisplayAll, L"\\\\?\\display#right", L"\\\\?\\display#left") == 0,
          "所有屏幕: the main Dock stays on the primary");
    Check(live::ResolveDockDisplay({}, live::kDockDisplayFixed, L"x", L"y") == -1, "no screens: nothing");

    // Unplug the right screen, plug it back in (reordered): the saved id finds it again.
    {
        std::vector<live::DockDisplay> two(three.begin(), three.begin() + 2);
        const std::wstring fixed = L"\\\\?\\display#right";
        Check(live::ResolveDockDisplay(two, live::kDockDisplayFixed, fixed, L"") == 0, "unplugged: on the primary for now");
        std::vector<live::DockDisplay> back = {three[0], three[2], three[1]};
        Check(live::ResolveDockDisplay(back, live::kDockDisplayFixed, fixed, L"") == 1, "plugged back: on it again");
        // The primary moved to another screen: a fixed screen that is now primary is still the one.
        std::vector<live::DockDisplay> swapped = three;
        swapped[0].primary = false;
        swapped[2].primary = true;
        Check(live::ResolveDockDisplay(swapped, live::kDockDisplayFixed, fixed, L"") == 2, "fixed survives a primary swap");
        Check(live::ResolveDockDisplay(swapped, live::kDockDisplayPrimary, fixed, L"") == 2, "仅主屏 follows the new primary");
    }

    // The edge strip.
    const RECT r = three[2].bounds;
    Check(live::AtDockDisplayEdge(0, {4000, 1079}, r, 3), "bottom edge, last row");
    Check(live::AtDockDisplayEdge(0, {4000, 1077}, r, 3), "bottom edge, within the margin");
    Check(!live::AtDockDisplayEdge(0, {4000, 1076}, r, 3), "above the strip");
    Check(!live::AtDockDisplayEdge(0, {4000, 1080}, r, 3), "below the screen is not on it");
    Check(!live::AtDockDisplayEdge(0, {3839, 1079}, r, 3), "the screen to the left is not this one");
    Check(live::AtDockDisplayEdge(1, {3840, 500}, r, 3), "left edge");
    Check(!live::AtDockDisplayEdge(1, {3843, 500}, r, 3), "off the left edge");
    Check(live::AtDockDisplayEdge(2, {5759, 500}, r, 3), "right edge");
    Check(!live::AtDockDisplayEdge(2, {5756, 500}, r, 3), "off the right edge");
    Check(live::AtDockDisplayEdge(0, {4000, 1079}, r, 0), "a zero margin still means one row");

    // 跟随: rest at another screen's edge for the delay.
    {
        live::DockFollowState st;
        const POINT right_edge{4500, 1079}, left_edge{-900, 1079}, middle{4500, 500}, primary_edge{1900, 2159};
        Check(live::StepDockFollow(three, 0, right_edge, 0, 3, 1000, 450, st) == -1, "arriving starts the wait");
        Check(live::StepDockFollow(three, 0, right_edge, 0, 3, 1300, 450, st) == -1, "not long enough");
        Check(live::StepDockFollow(three, 0, right_edge, 0, 3, 1450, 450, st) == 2, "450 ms: move to the right screen");
        Check(st.candidate == -1, "the wait resets after a move");
        Check(live::StepDockFollow(three, 2, right_edge, 0, 3, 1500, 450, st) == -1, "its own screen never moves it");
        Check(live::StepDockFollow(three, 2, right_edge, 0, 3, 3000, 450, st) == -1, "however long");
        // Leaving the edge restarts the wait.
        Check(live::StepDockFollow(three, 0, left_edge, 0, 3, 5000, 450, st) == -1, "left screen: wait");
        Check(live::StepDockFollow(three, 0, middle, 0, 3, 5300, 450, st) == -1, "left the edge");
        Check(live::StepDockFollow(three, 0, left_edge, 0, 3, 5500, 450, st) == -1, "back: the wait starts over");
        Check(live::StepDockFollow(three, 0, left_edge, 0, 3, 5800, 450, st) == -1, "300 ms of the new wait");
        Check(live::StepDockFollow(three, 0, left_edge, 0, 3, 5950, 450, st) == 1, "450 ms of the new wait: move left");
        // Sliding from one screen's edge to another's restarts it too.
        Check(live::StepDockFollow(three, 0, left_edge, 0, 3, 7000, 450, st) == -1, "left again");
        Check(live::StepDockFollow(three, 0, right_edge, 0, 3, 7400, 450, st) == -1, "switched screens");
        Check(live::StepDockFollow(three, 0, right_edge, 0, 3, 7700, 450, st) == -1, "only 300 ms on this one");
        Check(live::StepDockFollow(three, 0, right_edge, 0, 3, 7850, 450, st) == 2, "then it moves");
        // The edge depends on where the Dock docks.
        live::DockFollowState side;
        Check(live::StepDockFollow(three, 0, right_edge, 2, 3, 0, 450, side) == -1 && side.candidate == -1,
              "a right-docked Dock ignores the bottom edge");
        Check(live::StepDockFollow(three, 0, {5759, 300}, 2, 3, 0, 450, side) == -1 && side.candidate == 2,
              "but takes the right edge");
        Check(live::StepDockFollow(three, 2, primary_edge, 0, 3, 0, 450, st) == -1 && st.candidate == 0,
              "back to the primary works the same way");
        // One screen: nothing to follow.
        live::DockFollowState one;
        const std::vector<live::DockDisplay> single = {three[0]};
        Check(live::StepDockFollow(single, 0, primary_edge, 0, 3, 0, 450, one) == -1 &&
              live::StepDockFollow(single, 0, primary_edge, 0, 3, 5000, 450, one) == -1, "one screen never moves");
    }

    // The test split: one screen as two side by side.
    {
        const std::vector<live::DockDisplay> one = {three[0]};
        const auto split = live::SplitForTest(one);
        Check(split.size() == 2, "split makes two");
        Check(split[0].primary && !split[1].primary, "left half is primary");
        Check(split[0].bounds.right == 1920 && split[1].bounds.left == 1920 && split[1].bounds.right == 3840,
              "halves meet in the middle");
        Check(split[1].work.left == 1920 && split[1].work.bottom == 2112, "the right half keeps the work area height");
        Check(split[0].id != split[1].id, "the halves have their own ids");
        Check(live::SplitForTest(three).size() == 3, "several screens are left alone");
    }

    // Names: an unknown device keeps its GDI name as the id.
    {
        const auto ds = live::DockDisplaysFor({{L"\\\\.\\NOSUCHDISPLAY9", RECT{0, 0, 10, 10}, RECT{0, 0, 10, 8}, true}});
        Check(ds.size() == 1 && ds[0].id == L"\\\\.\\NOSUCHDISPLAY9" && ds[0].primary, "unknown device: its name as id");
        Check(live::DisplayDeviceInterfaceId(L"").empty(), "no name, no id");
    }

    // The settings string: new fields at the end, old strings keep 跟随.
    {
        pd::DockPrefs d;
        Check(d.display_mode == live::kDockDisplayFollow && d.display_pick == 0, "default: 跟随");
        pd::DockPrefs legacy;
        legacy.display_mode = 3;
        Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,1", legacy) && legacy.display_mode == 3,
              "an older string leaves the mode as it was");
        pd::DockPrefs fresh;
        Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,1", fresh) && fresh.display_mode == 0, "an old user upgrades to 跟随");
        d.display_mode = 2;
        d.display_pick = 3;
        pd::DockPrefs back;
        Check(pd::DecodeDockPrefs(pd::EncodeDockPrefs(d), back) && back == d, "round trip keeps mode and screen");
        Check(pd::EncodeDockPrefs(d).find(L",1,2,3") == pd::EncodeDockPrefs(d).size() - 10, "appended after the old fields");
        pd::DockPrefs clamp;
        Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,1,7,42", clamp) && clamp.display_mode == 3 && clamp.display_pick == 9,
              "out-of-range values are clamped");
    }

    // 样式: the plugin does not know it until the host says, so its strings leave the host's choice alone.
    {
        pd::DockPrefs host;
        host.style = 1;
        Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,1,0,0,1", host) && host.style == 1, "an older string keeps 流转栏");
        Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,1,0,0,1,2", host) && host.style == 1, "'as it is' keeps 流转栏");
        Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,1,0,0,1,0", host) && host.style == 0, "the Dock picked");
        pd::DockPrefs d;
        d.style = 1;
        pd::DockPrefs back;
        Check(pd::DecodeDockPrefs(pd::EncodeDockPrefs(d), back) && back.style == 1, "round trip keeps 流转栏");
        Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,1,0,0,1,9", back) && back.style == 1, "out of range: as it was");
    }

    std::printf("dock_display_test: %d/%d passed\n", g_total - g_fail, g_total);
    return g_fail ? 1 : 0;
}
