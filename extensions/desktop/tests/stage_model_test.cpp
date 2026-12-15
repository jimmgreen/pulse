// stage_model_test.cpp - 台前调度 rules (stage_model.h) and strip reveal gates (stage_reveal.h).
#include "host/stage/stage_model.h"
#include "host/stage/stage_reveal.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

using namespace pulse::desktop::stage;

namespace {
int g_failures = 0, g_cases = 0;
void Check(bool ok, const char* name) {
    ++g_cases;
    g_failures += ok ? 0 : 1;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}
bool Has(const std::vector<WinId>& v, WinId x) { return std::find(v.begin(), v.end(), x) != v.end(); }

// Windows: 1,2 Pulse (two windows), 3 browser, 4 chat, 5 AutoCAD (fullscreen).
std::vector<LiveWindow> Desk(bool with_cad = false) {
    std::vector<LiveWindow> v{{1, L"pulse"}, {2, L"pulse"}, {3, L"web"}, {4, L"chat"}};
    if (with_cad) v.insert(v.begin(), LiveWindow{5, L"acad", false, true});
    return v;
}
// What the windows look like after a plan was carried out.
void Apply(std::vector<LiveWindow>& live, const Plan& p) {
    for (auto& w : live) {
        if (Has(p.stash, w.id)) w.minimized = true;
        if (Has(p.bring, w.id)) w.minimized = false;
    }
}
std::vector<WinId> StageWins(const StageModel& m) { return m.Stage() ? m.Stage()->windows : std::vector<WinId>{}; }
}  // namespace

int main() {
    // --- Arrange ---------------------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        const Plan p = m.Arrange(live, 1, 0);
        Check(StageWins(m).size() == 2 && Has(StageWins(m), 1) && Has(StageWins(m), 2),
              "arrange: the foreground app keeps all its windows on the stage");
        Check(p.stash.size() == 2 && Has(p.stash, 3) && Has(p.stash, 4) && !Has(p.stash, 1),
              "arrange: every other app goes to the strip");
        Check(m.Strip().size() == 2 && m.Find(m.Strip()[0])->windows[0] == 3,
              "arrange: the strip keeps the z-order (most recent first)");
        Check(p.focus == 0, "arrange: does not move the focus");
    }
    {
        StageModel m;
        auto live = Desk(true);
        const Plan p = m.Arrange(live, 1, 0);
        Check(!Has(p.stash, 5) && m.Managed(5) && !m.Stashed(5),
              "arrange: a fullscreen app is never minimised, it stays behind");
    }
    {
        StageModel m;
        std::vector<LiveWindow> live{{1, L"pulse"}, {3, L"web", true}};
        m.Arrange(live, 1, 0);
        Check(!m.Managed(3), "arrange: a window the user had minimised stays the Dock's");
    }

    // --- Switch -----------------------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        const uint32_t web = m.GroupOf(3)->id, pulse = m.GroupOf(1)->id;
        const Plan p = m.Switch(web, 200);
        Check(Has(p.bring, 3) && p.focus == 3 && Has(p.stash, 1) && Has(p.stash, 2),
              "switch: the card comes up, the stage goes down");
        Check(m.Strip().front() == pulse && std::find(m.Strip().begin(), m.Strip().end(), web) == m.Strip().end(),
              "switch: the old stage is first in the strip, the picked card leaves it");
        // Before the switch is carried out the old windows are still up and 3 still down: nothing is misread.
        const Plan early = m.Sync(live, 1, 250);
        Check(early.Empty() && m.Stage()->id == web,
              "switch: a stash or restore still on its way is not read as the user's doing");
        Apply(live, p);
        const Plan settled = m.Sync(live, 3, 400);
        Check(settled.Empty() && m.Stashed(1) && !m.Stashed(3), "switch: settles once carried out");
    }

    // --- External return (Alt+Tab / Dock) ---------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        // The user Alt+Tabs to the chat window: Windows restores it.
        for (auto& w : live) if (w.id == 4) w.minimized = false;
        const Plan p = m.Sync(live, 4, 500);
        Check(m.Stage() && m.Stage()->windows == std::vector<WinId>{4} && Has(p.stash, 1) && Has(p.stash, 2),
              "return: a tucked-away window brought back by the user takes the stage");
        Check(!Has(p.stash, 4) && p.focus == 4, "return: and keeps the focus");
    }

    // --- Focus alone does not swap ----------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        const Plan p = m.Sync(live, 0x9999, 200);   // a launcher / popup we do not manage took the focus
        Check(p.Empty() && Has(StageWins(m), 1), "focus: an unmanaged window taking focus changes nothing");
    }

    // --- Stash that never happens -----------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        m.Arrange(live, 1, 0);   // the stash is never carried out (window hung)
        m.Sync(live, 1, 500);
        Check(m.Stashed(3), "stash: still waiting before the settle time");
        m.Sync(live, 1, 500 + StageModel::kSettleMs);
        Check(!m.Stashed(3) && Has(StageWins(m), 3), "stash: a window that would not go down stays on the stage");
    }

    // --- User minimises / closes ------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        for (auto& w : live) if (w.id == 2) w.minimized = true;
        const Plan p = m.Sync(live, 1, 200);
        Check(!m.Managed(2) && p.Empty() && Has(StageWins(m), 1), "minimise: the user's own minimise goes to the Dock");
        for (auto& w : live) if (w.id == 1) w.minimized = true;
        const Plan refill = m.Sync(live, 0, 300);
        Check(m.Stage() && Has(refill.bring, 3) && m.Stage()->windows[0] == 3,
              "minimise: when the stage empties the most recent card comes forward");
    }
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        live.erase(std::remove_if(live.begin(), live.end(), [](const LiveWindow& w) { return w.id <= 2; }), live.end());
        const Plan p = m.Sync(live, 0, 200);
        Check(Has(p.bring, 3) && m.Stage()->windows[0] == 3, "close: closing the stage's last window brings the next card");
        Check(!m.Managed(1) && !m.Managed(2), "close: closed windows leave the model");
    }

    // --- Win+D / Win+M (the desktop in front) ---------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        for (auto& w : live) if (w.id == 1 || w.id == 2) w.minimized = true;   // Win+D took the stage down too
        Plan p = m.Sync(live, 0, 200, /*desktop_front=*/true);
        Check(p.Empty() && m.Managed(1) && m.Managed(2) && m.Stage() && m.Stage()->windows.size() == 2,
              "win+d: the stage's windows going down with the desktop stay the stage, nothing refills it");
        for (auto& w : live) if (w.id == 1 || w.id == 2) w.minimized = false;   // Win+D again
        p = m.Sync(live, 1, 300);
        Check(p.Empty() && m.Stage() && m.Stage()->windows.size() == 2 && m.Strip().size() == 2,
              "win+d: they come back as the same stage");
        for (auto& w : live) if (w.id == 1 || w.id == 2) w.minimized = true;
        m.Sync(live, 0, 400, true);
        p = m.Switch(m.GroupOf(3)->id, 500);   // a card picked while the desktop shows
        Check(Has(p.bring, 3) && m.Strip().front() == m.GroupOf(1)->id, "win+d: a card picked from the desktop takes the stage");
    }

    // --- New windows ------------------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        live.insert(live.begin(), LiveWindow{6, L"pulse"});
        Plan p = m.Sync(live, 6, 200);
        Check(p.Empty() && Has(StageWins(m), 6), "new: a new window of the stage's app joins the stage");
        live.insert(live.begin(), LiveWindow{7, L"notes"});
        p = m.Sync(live, 1, 300);
        Check(p.Empty() && Has(StageWins(m), 7), "new: a window opened in the background joins the stage, nothing goes down");
        live.insert(live.begin(), LiveWindow{8, L"web"});
        p = m.Sync(live, 8, 400);
        Check(m.Stage() && Has(m.Stage()->windows, 8) && Has(m.Stage()->windows, 3) && Has(p.bring, 3) && Has(p.stash, 1),
              "new: a window the user opened takes the stage with its app's waiting windows");
        Apply(live, p);
        m.Sync(live, 8, 450);
        live.insert(live.begin(), LiveWindow{9, L"calc"});
        p = m.Sync(live, 9, 900 + StageModel::kFocusSettleMs);
        Check(m.Stage() && m.Stage()->windows == std::vector<WinId>{9} && Has(p.stash, 8),
              "new: a new app opened by the user takes the stage alone");
    }

    // --- Fullscreen left behind -------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk(true);
        Apply(live, m.Arrange(live, 5, 0));
        m.Sync(live, 5, 100);
        Check(m.Stage() && m.Stage()->windows == std::vector<WinId>{5}, "fullscreen: AutoCAD in front owns the stage");
        const uint32_t chat = m.GroupOf(4)->id;
        Plan p = m.Switch(chat, 200);
        Check(!Has(p.stash, 5) && Has(p.bring, 4), "fullscreen: switching away never minimises AutoCAD");
        Check(m.Strip().front() == m.GroupOf(5)->id, "fullscreen: AutoCAD gets a card in the strip");
        Apply(live, p);
        p = m.Sync(live, 5, 300);   // focus still on AutoCAD right after the switch
        Check(p.Empty() && m.Stage()->id == chat, "fullscreen: the old focus right after a switch does not bounce back");
        p = m.Sync(live, 5, 200 + StageModel::kFocusSettleMs + 50);   // the user clicks AutoCAD behind the chat
        Check(m.Stage() && m.Stage()->windows == std::vector<WinId>{5} && Has(p.stash, 4),
              "fullscreen: clicking AutoCAD behind the stage brings it back");
    }

    // --- Merge / Detach ---------------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        const uint32_t chat = m.GroupOf(4)->id;
        Plan p = m.Merge(chat, 200);
        Check(Has(p.bring, 4) && p.stash.empty() && Has(StageWins(m), 4) && Has(StageWins(m), 1) && !m.Find(chat),
              "merge: a card dropped on the stage joins it, nothing goes down");
        Apply(live, p);
        m.Sync(live, 4, 300);
        p = m.Detach(4, 400);
        Check(Has(p.stash, 4) && m.Strip().front() == m.GroupOf(4)->id && !Has(StageWins(m), 4),
              "detach: a window dropped on the strip becomes the first card");
        p = m.Detach(4, 500);
        Check(p.Empty(), "detach: a window that is not on the stage is ignored");
    }

    // --- Release ----------------------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk(true);
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        const Plan p = m.ReleaseAll();
        Check(Has(p.bring, 3) && Has(p.bring, 4) && !Has(p.bring, 1) && p.focus == 1 && !m.Stage() && m.Strip().empty(),
              "release: turning off brings every tucked-away window back, the stage keeps the focus");
    }

    // --- Leaving one app out ----------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        const Plan p = m.ReleaseApp(L"chat", 200);
        Check(Has(p.bring, 4) && !m.Managed(4) && m.Strip().size() == 1 && Has(StageWins(m), 1),
              "exclude: the app's tucked-away window comes back and leaves 台前调度");
        const Plan q = m.ReleaseApp(L"pulse", 300);
        Check(!m.Managed(1) && m.Stage() && m.Stage()->windows[0] == 3 && Has(q.bring, 3),
              "exclude: excluding the stage's app brings the next card forward");
    }

    // --- Rapid switching --------------------------------------------------------------------
    {
        StageModel m;
        auto live = Desk();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        const uint32_t web = m.GroupOf(3)->id, chat = m.GroupOf(4)->id;
        const Plan a = m.Switch(web, 200);
        const Plan b = m.Switch(chat, 210);   // before the first one was carried out
        Apply(live, a);
        Apply(live, b);
        m.Sync(live, 4, 400);
        const bool only_chat_up = std::all_of(live.begin(), live.end(), [](const LiveWindow& w) { return w.minimized == (w.id != 4); });
        Check(Has(b.stash, 3) && only_chat_up && m.Stage()->id == chat, "rapid: a second pick before the first landed ends on the second");
    }

    // --- Seats: more than one app on the stage ------------------------------------------------
    // Windows: 1,2 pulse; 3 web; 4 chat; 6 notes; 7 mail (front to back).
    auto desk6 = [] {
        return std::vector<LiveWindow>{{1, L"pulse"}, {2, L"pulse"}, {3, L"web"}, {4, L"chat"}, {6, L"notes"}, {7, L"mail"}};
    };
    auto stage_ids = [](const StageModel& m) {
        std::vector<std::wstring> apps;
        for (const uint32_t g : m.StageGroups()) apps.push_back(m.AppOf(m.Find(g)->windows.front()));
        return apps;
    };
    using Apps = std::vector<std::wstring>;
    {
        StageModel m;
        m.SetSeats(3, 0);
        auto live = desk6();
        const Plan p = m.Arrange(live, 1, 0);
        Check(stage_ids(m) == Apps{L"pulse", L"web", L"chat"} && p.stash == std::vector<WinId>{6, 7},
              "seats: turning on keeps the front apps up while seats are left, the rest go to the strip");
        Apply(live, p);
        m.Sync(live, 1, 100);
        Check(m.NextOut() == m.GroupOf(4)->id, "seats: on a full stage the group used longest ago is the next to go back");

        Plan q = m.Switch(m.GroupOf(6)->id, 1000);
        Check(q.stash == std::vector<WinId>{4} && Has(q.bring, 6) && q.focus == 6 && stage_ids(m) == Apps{L"notes", L"pulse", L"web"} &&
                  m.Strip().front() == m.GroupOf(4)->id,
              "seats: a pick on a full stage sends back only the stalest group");
        Apply(live, q);
        m.Sync(live, 6, 1100);
        q = m.Sync(live, 3, 1000 + StageModel::kFocusSettleMs + 100);   // the user clicks the browser behind
        Check(q.Empty() && stage_ids(m) == Apps{L"web", L"notes", L"pulse"} && m.NextOut() == m.GroupOf(1)->id,
              "seats: moving between the stage's windows makes that app the most recent, nothing moves");
        q = m.Switch(m.GroupOf(7)->id, 3000);
        Check(q.stash.size() == 2 && Has(q.stash, 1) && Has(q.stash, 2) && Has(q.bring, 7) && stage_ids(m) == Apps{L"mail", L"web", L"notes"},
              "seats: the next pick sends back the app used longest ago (all of its windows)");
        Apply(live, q);
        m.Sync(live, 7, 3100);

        // Alt+Tab / the Dock brings back a tucked-away window: it comes up next to the others.
        for (auto& w : live) if (w.id == 4) w.minimized = false;
        q = m.Sync(live, 4, 4500);
        Check(Has(q.stash, 6) && !Has(q.stash, 3) && !Has(q.stash, 7) && stage_ids(m) == Apps{L"chat", L"mail", L"web"} && q.focus == 4,
              "seats: a window brought back by the user comes up next to the others, only the stalest goes back");
        Apply(live, q);
        m.Sync(live, 4, 4600);

        q = m.Merge(m.GroupOf(1)->id, 6000);   // Shift+click
        Check(q.stash.empty() && Has(q.bring, 1) && Has(q.bring, 2) && m.StageGroups().size() == 4 && m.GroupOf(1) != m.GroupOf(4),
              "seats: Shift joins without sending anyone back, as its own group");
        Apply(live, q);
        m.Sync(live, 1, 6100);
        q = m.Switch(m.GroupOf(6)->id, 7000);
        Check(q.stash == std::vector<WinId>{3} && m.StageGroups().size() == 4,
              "seats: a stage grown past its seats sends back one group per pick, not several");
        Apply(live, q);
        m.Sync(live, 6, 7100);

        const uint32_t mail = m.GroupOf(7)->id;
        q = m.Evict(mail, 8000);   // the stage bar's ×
        Check(q.stash == std::vector<WinId>{7} && !q.bring.size() && m.Strip().front() == mail && !m.OnStage(mail) &&
                  m.StageGroups().size() == 3 && q.focus == 6,
              "seats: × sends that app back alone; the focus goes to the most recent one left");
        Apply(live, q);
        m.Sync(live, 6, 8100);

        q = m.Solo(m.GroupOf(4)->id, 9000);   // Ctrl+click / 只看它
        Check(Has(q.stash, 6) && Has(q.stash, 1) && Has(q.stash, 2) && !Has(q.stash, 4) && m.StageGroups().size() == 1 &&
                  m.Stage()->id == m.GroupOf(4)->id && m.Strip().front() == m.GroupOf(6)->id,
              "seats: only-this sends every other app back, the most recent first in the strip");
        Apply(live, q);
        m.Sync(live, 4, 9100);
    }
    {
        StageModel m;
        m.SetSeats(3, 0);
        auto live = desk6();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        Plan q = m.Evict(m.GroupOf(4)->id, 200);
        Apply(live, q);
        m.Sync(live, 1, 300);
        q = m.Switch(m.GroupOf(6)->id, 1000);
        Check(q.stash.empty() && Has(q.bring, 6) && m.StageGroups().size() == 3, "seats: a free seat takes the card, nobody goes back");
        Apply(live, q);
        m.Sync(live, 6, 1100);

        q = m.SetSeats(1, 2000);
        Check(Has(q.stash, 1) && Has(q.stash, 3) && !Has(q.stash, 6) && m.StageGroups().size() == 1 && m.Stage()->id == m.GroupOf(6)->id,
              "seats: fewer seats send the stalest apps back");
        Apply(live, q);
        m.Sync(live, 6, 2100);
        q = m.SetSeats(3, 2200);
        Check(q.Empty() && m.StageGroups().size() == 1, "seats: more seats bring nobody back by themselves");
    }
    {
        StageModel m;
        m.SetSeats(3, 0);
        auto live = desk6();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        live.erase(std::remove_if(live.begin(), live.end(), [](const LiveWindow& w) { return w.id == 3; }), live.end());
        Plan q = m.Sync(live, 1, 200);
        Check(q.Empty() && stage_ids(m) == Apps{L"pulse", L"chat"}, "seats: closing one stage app leaves the others, nothing refills");

        live.insert(live.begin(), LiveWindow{8, L"calc"});
        q = m.Sync(live, 8, 300);
        Check(q.stash.empty() && stage_ids(m) == Apps{L"calc", L"pulse", L"chat"}, "seats: an app the user opens takes a free seat");
        live.insert(live.begin(), LiveWindow{9, L"paint"});
        q = m.Sync(live, 9, 1300);
        Check(q.stash == std::vector<WinId>{4} && stage_ids(m) == Apps{L"paint", L"calc", L"pulse"},
              "seats: an app opened on a full stage sends back only the stalest");
        Apply(live, q);
        m.Sync(live, 9, 1400);

        live.insert(live.begin(), LiveWindow{10, L"pulse"});
        q = m.Sync(live, 10, 2600);
        Check(q.Empty() && Has(m.GroupOf(1)->windows, 10) && m.StageGroups().size() == 3,
              "seats: a new window of a stage app joins that app, not the front one");

        const Plan r = m.ReleaseAll();
        Check(Has(r.bring, 4) && Has(r.bring, 6) && r.focus == 9 && m.StageGroups().empty(),
              "seats: turning off brings everything back, the most recent app keeps the focus");
    }

    {
        // 锁成组合 / 拆开组合.
        StageModel m;
        m.SetSeats(3, 0);
        auto live = desk6();
        Apply(live, m.Arrange(live, 1, 0));
        m.Sync(live, 1, 100);
        const uint32_t combo = m.LockStage();
        Check(combo && m.StageGroups().size() == 1 && m.Find(combo)->windows == std::vector<WinId>{4, 3, 2, 1} && m.Strip().size() == 2,
              "lock: the stage's apps become one group, back to front as they stood, nothing moves");
        Plan q = m.Switch(m.GroupOf(6)->id, 1000);
        Apply(live, q);
        m.Sync(live, 6, 1100);
        q = m.Switch(m.GroupOf(7)->id, 2000);
        Check(q.stash.empty() && m.StageGroups().size() == 3, "lock: a combo takes one seat");
        Apply(live, q);
        m.Sync(live, 7, 2100);
        q = m.Evict(combo, 3000);
        Check(q.stash.size() == 4 && Has(q.stash, 1) && Has(q.stash, 4) && m.Strip().front() == combo, "lock: the combo goes back together");
        Apply(live, q);
        m.Sync(live, 7, 3100);
        q = m.Switch(combo, 4000);
        Check(q.bring.size() == 4 && q.stash.empty() && m.Stage()->id == combo, "lock: and comes back together");
        Apply(live, q);
        m.Sync(live, 1, 4100);
        Check(m.Split(combo) && m.StageGroups().size() == 5 && m.GroupOf(1) == m.GroupOf(2) && m.GroupOf(3) != m.GroupOf(1) &&
                  m.GroupOf(4) != m.GroupOf(3) && m.StageGroups().front() == m.GroupOf(1)->id && m.StageGroups()[1] == m.GroupOf(3)->id,
              "split: one group per app, in the combo's place, the front window's app first");
        Check(!m.Split(m.GroupOf(3)->id), "split: a single app's group stays as it is");
        StageModel one;
        auto l2 = desk6();
        Apply(l2, one.Arrange(l2, 1, 0));
        Check(one.LockStage() == 0, "lock: one group on the stage: nothing to lock");
    }

    // --- Reveal gates -----------------------------------------------------------------------
    {
        for (bool right : {false, true}) {
            const auto hit = [right](int x, int y) { return HitSide(x, y, 3840, 2068, right, 1.5f); };
            const int side = right ? 3839 : 0;
            const int step = right ? -1 : 1;
            Check(hit(1200, 48) == SideHit::Away && hit(side, 0) == SideHit::Away &&
                  hit(side, 143) == SideHit::Away, "side: title, menu and top corners do not arm reveal");
            Check(hit(side, 144) == SideHit::Edge && hit(side + step, 600) == SideHit::Edge &&
                  hit(side + 2 * step, 600) == SideHit::Near && hit(side + 32 * step, 600) == SideHit::Away,
                  "side: only the outer two pixels start dwell");
            Check(hit(side - step, 600) == SideHit::Away && hit(3839 - side, 600) == SideHit::Away &&
                  hit(side, -1) == SideHit::Away && hit(side, 2068) == SideHit::Away,
                  "side: adjacent monitor, opposite edge and rows outside work area are excluded");
        }
        Check(HitSide(0, 95, 1920, 1040, false, 1.0f) == SideHit::Away &&
              HitSide(0, 96, 1920, 1040, false, 1.0f) == SideHit::Edge &&
              HitSide(0, 100, 640, 400, false, 2.0f) == SideHit::Edge,
              "side: menu guard scales with DPI but leaves room on short screens");
    }
    {
        RevealInput in;
        Check(DecideReveal(in) == Reveal::Shown, "reveal: nothing covers the band, the strip is there");
        in.strip_covered = true;
        Check(DecideReveal(in) == Reveal::Hidden, "reveal: covered, pointer elsewhere");
        in.at_edge = true; in.dwell_ms = 200;
        Check(DecideReveal(in) == Reveal::Waiting, "reveal: covered, resting");
        in.dwell_ms = 260;
        Check(DecideReveal(in) == Reveal::Reveal, "reveal: covered, 250 ms at the edge");
        in.button_held = true;
        Check(DecideReveal(in) == Reveal::Suppressed, "reveal: covered, a button held");
        in.button_held = false; in.moving_window = true; in.dwell_ms = 0;
        Check(DecideReveal(in) == Reveal::Reveal, "reveal: dragging a window to the edge shows the drop target");
    }
    {
        RevealInput in;
        in.foreground = ForegroundKind::Fullscreen;
        in.at_edge = true; in.dwell_ms = 500; in.push_dip = 10;
        Check(DecideReveal(in) == Reveal::Waiting, "reveal: fullscreen, rest alone is not enough");
        in.push_dip = 61;
        Check(DecideReveal(in) == Reveal::Reveal, "reveal: fullscreen, rest + push");
        in.button_held = true;
        Check(DecideReveal(in) == Reveal::Suppressed, "reveal: fullscreen, button held (drawing in AutoCAD)");
        in.button_held = false; in.ms_since_release = 120;
        Check(DecideReveal(in) == Reveal::Suppressed, "reveal: fullscreen, just released");
        in.ms_since_release = 1e9; in.app_rule_off = true;
        Check(DecideReveal(in) == Reveal::Disabled, "reveal: fullscreen, acad.exe rule off");
        in.app_rule_off = false; in.fullscreen_mode = FullscreenReveal::HotkeyOnly;
        Check(DecideReveal(in) == Reveal::Hidden, "reveal: fullscreen, hotkey only ignores the edge");
        in.foreground = ForegroundKind::Exclusive; in.fullscreen_mode = FullscreenReveal::Push;
        Check(DecideReveal(in) == Reveal::Disabled, "reveal: exclusive fullscreen never shows");
        RevealInput cov;
        cov.foreground = ForegroundKind::Covering;
        cov.strip_covered = true;
        cov.at_edge = true; cov.dwell_ms = 300;
        Check(DecideReveal(cov) == Reveal::Waiting, "reveal: maximised, 250 ms is not enough");
        cov.dwell_ms = 430;
        Check(DecideReveal(cov) == Reveal::Reveal, "reveal: maximised, 420 ms without a push");
        cov.button_held = true;
        Check(DecideReveal(cov) == Reveal::Suppressed, "reveal: maximised, a button held (panning a drawing)");
        Check(!HotkeyMayReveal(ForegroundKind::Exclusive, FullscreenReveal::Push, false) &&
              HotkeyMayReveal(ForegroundKind::Fullscreen, FullscreenReveal::HotkeyOnly, false) &&
              !HotkeyMayReveal(ForegroundKind::Fullscreen, FullscreenReveal::Push, true),
              "hotkey: exclusive and per-app off refuse, hotkey-only accepts");
    }

    std::printf("Stage model: %d cases, %d failures\n", g_cases, g_failures);
    return g_failures ? 1 : 0;
}
