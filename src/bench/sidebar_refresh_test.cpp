#include "../app/sidebar_refresh_schedule.h"
#include "../app/sidebar_visibility.h"
#include <cstdio>

int main() {
    using pulse::app::SidebarRefreshSchedule;
    bool passed = true;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        passed = passed && ok;
    };
    {
        using namespace pulse::app;
        constexpr int tags = static_cast<int>(SidebarSectionId::Tags);
        constexpr int work = static_cast<int>(SidebarSectionId::Workspaces);
        constexpr int saved = static_cast<int>(SidebarSectionId::SavedSearches);
        constexpr int drives = static_cast<int>(SidebarSectionId::Drives);
        constexpr uint32_t omitted = (1u << tags) | (1u << work) | (1u << saved);
        check(EffectiveSidebarHidden(0, true) == omitted && EffectiveSidebarHidden(0, false) == 0,
              "old layouts: Lite menu and sidebar agree on all three omitted groups");
        const uint32_t original = (1u << tags) | (1u << drives);
        const auto shown = ToggleSidebarVisibility(original, true, tags);
        check(EffectiveSidebarHidden(shown, true) == ((1u << work) | (1u << saved) | (1u << drives)) &&
              EffectiveSidebarHidden(shown, false) == original,
              "revealing tags in Lite preserves other hidden groups and full layout");
        const auto saved_state = SidebarVisibilityState(shown, LiteShownSections(shown));
        check(saved_state == shown && static_cast<int>(shown) > 0 &&
              ToggleSidebarVisibility(saved_state, true, tags) == original,
              "Lite additions round trip and can be hidden again");
        const auto both = ToggleSidebarVisibility(ToggleSidebarVisibility(shown, true, work), true, saved);
        check(EffectiveSidebarHidden(both, true) == (1u << drives) &&
              EffectiveSidebarHidden(ToggleSidebarVisibility(both, true, drives), true) == 0 &&
              ToggleSidebarVisibility(both, true, -1) == both,
              "workspaces, saved searches and regular sections toggle independently");
    }
    SidebarRefreshSchedule schedule;
    schedule.Request(true);
    check(schedule.Begin() == true, "initial request rebuilds sidebar");
    for (uint64_t now = 0; now < 120000; now += 25) schedule.Tick(now);
    check(!schedule.Begin(), "timer does not overlap or queue behind slow read");
    schedule.Complete(120000);
    check(!schedule.Begin(), "slow read does not trigger an immediate timer retry");
    schedule.Tick(149999);
    check(!schedule.Begin(), "capacity polling waits thirty seconds after completion");
    schedule.Tick(150000);
    check(schedule.Begin() == false, "periodic refresh queries capacity only");
    for (int i = 0; i < 100; ++i) schedule.Request(false);
    check(!schedule.Begin(), "operation and F5 bursts do not overlap current read");
    schedule.Complete(150100);
    check(schedule.Begin() == false, "event during read causes one follow-up capacity query");
    schedule.Complete(150200);
    check(!schedule.Begin(), "event burst coalesces to a single follow-up");
    schedule.Request(false);
    check(schedule.Begin() == false, "manual refresh starts immediately");
    schedule.Request(true);
    schedule.Request(false);
    check(schedule.RebuildPending(), "device or language rebuild supersedes stale snapshot");
    schedule.Complete(150300);
    check(schedule.Begin() == true, "capacity request cannot downgrade pending rebuild");
    schedule.Complete(150400);
    check(!schedule.RebuildPending() && !schedule.Begin(), "completed rebuild clears pending state");
    return passed ? 0 : 1;
}
