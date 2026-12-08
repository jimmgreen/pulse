// stage_model.cpp - see stage_model.h.
#include "host/stage/stage_model.h"

#include <algorithm>
#include <unordered_set>

namespace pulse::desktop::stage {
namespace {

void Append(Plan& into, const Plan& p) {
    into.stash.insert(into.stash.end(), p.stash.begin(), p.stash.end());
    into.bring.insert(into.bring.end(), p.bring.begin(), p.bring.end());
    if (p.focus) into.focus = p.focus;
}

template <class V, class T>
void EraseValue(V& v, const T& x) {
    v.erase(std::remove(v.begin(), v.end(), x), v.end());
}

template <class V, class T>
bool Contains(const V& v, const T& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
}

}  // namespace

StageModel::Win* StageModel::FindWin(WinId id) noexcept {
    for (auto& w : wins_) if (w.id == id) return &w;
    return nullptr;
}

const StageModel::Win* StageModel::FindWin(WinId id) const noexcept {
    for (const auto& w : wins_) if (w.id == id) return &w;
    return nullptr;
}

Group* StageModel::FindGroup(uint32_t id) noexcept {
    if (!id) return nullptr;
    for (auto& g : groups_) if (g.id == id) return &g;
    return nullptr;
}

Group* StageModel::GroupContaining(WinId id) noexcept {
    for (auto& g : groups_) if (Contains(g.windows, id)) return &g;
    return nullptr;
}

uint32_t StageModel::NewGroup(std::vector<WinId> windows) {
    const uint32_t id = next_++;
    groups_.push_back(Group{id, std::move(windows)});
    return id;
}

void StageModel::DropGroup(uint32_t id) {
    EraseValue(strip_, id);
    EraseValue(stage_, id);
    groups_.erase(std::remove_if(groups_.begin(), groups_.end(), [id](const Group& g) { return g.id == id; }),
                  groups_.end());
}

void StageModel::RemoveWindow(WinId id) {
    if (Group* g = GroupContaining(id)) {
        EraseValue(g->windows, id);
        if (g->windows.empty()) DropGroup(g->id);
    }
    wins_.erase(std::remove_if(wins_.begin(), wins_.end(), [id](const Win& w) { return w.id == id; }), wins_.end());
}

void StageModel::StashGroup(Group& g, Plan& plan, uint64_t now) {
    for (const WinId id : g.windows) {
        Win* w = FindWin(id);
        if (!w) continue;
        if (w->fullscreen) {
            // Left where it is: minimising a fullscreen app can cost a D3D app its device.
            if (w->state == State::OnStage || w->state == State::Restoring) w->state = State::Behind;
            continue;
        }
        if (w->state == State::OnStage || w->state == State::Restoring || w->state == State::Behind) {
            w->state = State::Stashing;
            w->since = now;
            plan.stash.push_back(id);
        }
    }
}

void StageModel::BringGroup(Group& g, Plan& plan, uint64_t now, WinId focus) {
    for (const WinId id : g.windows) {
        Win* w = FindWin(id);
        if (!w) continue;
        if (w->state == State::Stashing || w->state == State::Stashed) {
            w->state = State::Restoring;
            w->since = now;
            plan.bring.push_back(id);
        } else if (w->state == State::Behind || w->state == State::Restoring) {
            if (w->state == State::Behind) w->state = State::OnStage;
            plan.bring.push_back(id);
        }
    }
    plan.focus = (focus && Contains(g.windows, focus)) ? focus : (g.windows.empty() ? 0 : g.windows.back());
}

void StageModel::SendBack(uint32_t group, Plan& plan, uint64_t now) {
    Group* g = FindGroup(group);
    if (!g) return;
    EraseValue(stage_, group);
    StashGroup(*g, plan, now);
    EraseValue(strip_, group);
    strip_.insert(strip_.begin(), group);
}

void StageModel::FocusFront(Plan& plan) {
    if (Group* s = StageGroup(); s && !s->windows.empty()) plan.focus = s->windows.back();
}

Plan StageModel::Join(uint32_t group, uint64_t now, WinId focus, bool evict) {
    Plan p;
    Group* g = FindGroup(group);
    if (!g) return p;
    if (OnStage(group)) {
        // Already up: it is the most recent now, and gets the focus.
        EraseValue(stage_, group);
        stage_.insert(stage_.begin(), group);
        if (!g->windows.empty()) p.focus = (focus && Contains(g->windows, focus)) ? focus : g->windows.back();
        return p;
    }
    // Full: only the group used longest ago steps back (a stage grown past its seats by Shift stays that size).
    if (evict && !stage_.empty() && stage_.size() >= seats_) SendBack(stage_.back(), p, now);
    EraseValue(strip_, group);
    stage_.insert(stage_.begin(), group);
    focus_settle_until_ = now + kFocusSettleMs;
    BringGroup(*FindGroup(group), p, now, focus);
    return p;
}

Plan StageModel::TakeAlone(uint32_t group, uint64_t now, WinId focus) {
    Plan p;
    if (!FindGroup(group)) return p;
    // Every other group goes back; the most recent of them ends up first in the strip.
    const std::vector<uint32_t> others = [&] {
        std::vector<uint32_t> v;
        for (const uint32_t id : stage_) if (id != group) v.push_back(id);
        return v;
    }();
    for (auto it = others.rbegin(); it != others.rend(); ++it) SendBack(*it, p, now);
    const bool changed = !others.empty() || !OnStage(group);
    EraseValue(strip_, group);
    stage_.assign(1, group);
    if (changed) focus_settle_until_ = now + kFocusSettleMs;
    BringGroup(*FindGroup(group), p, now, focus);
    return p;
}

Group* StageModel::StageGroupForApp(const std::wstring& app) noexcept {
    for (const uint32_t id : stage_) {
        Group* g = FindGroup(id);
        if (!g) continue;
        for (const WinId w : g->windows)
            if (const Win* x = FindWin(w); x && x->app == app) return g;
    }
    return nullptr;
}

Group* StageModel::GroupForApp(const std::wstring& app, bool stage_first) noexcept {
    if (stage_first)
        if (Group* s = StageGroupForApp(app)) return s;
    for (const uint32_t id : strip_) {
        Group* g = FindGroup(id);
        if (!g) continue;
        for (const WinId w : g->windows)
            if (const Win* x = FindWin(w); x && x->app == app) return g;
    }
    return nullptr;
}

Plan StageModel::SetSeats(size_t seats, uint64_t now) {
    seats_ = std::clamp<size_t>(seats, 1, kMaxSeats);
    Plan p;
    while (stage_.size() > seats_) SendBack(stage_.back(), p, now);
    if (!p.Empty()) FocusFront(p);
    return p;
}

Plan StageModel::Arrange(const std::vector<LiveWindow>& live, WinId foreground, uint64_t now) {
    Clear();
    Plan p;
    std::vector<std::wstring> order;               // apps, front-most first
    std::vector<std::vector<WinId>> per_app;       // their windows, front to back
    std::wstring stage_app;
    for (const auto& lw : live) {
        if (!lw.id || lw.minimized || FindWin(lw.id)) continue;
        wins_.push_back(Win{lw.id, lw.app, State::OnStage, lw.fullscreen, now});
        auto it = std::find(order.begin(), order.end(), lw.app);
        if (it == order.end()) {
            order.push_back(lw.app);
            per_app.emplace_back();
            it = order.end() - 1;
        }
        per_app[static_cast<size_t>(it - order.begin())].push_back(lw.id);
        if (lw.id == foreground) stage_app = lw.app;
    }
    if (order.empty()) return p;
    if (stage_app.empty()) stage_app = order.front();
    // On the stage: the foreground app, then the apps just behind it while seats are left.
    std::vector<std::wstring> up{stage_app};
    for (const auto& a : order)
        if (up.size() < seats_ && a != stage_app) up.push_back(a);
    std::vector<uint32_t> up_groups(up.size(), 0);
    for (size_t i = 0; i < order.size(); ++i) {
        std::vector<WinId> back_to_front(per_app[i].rbegin(), per_app[i].rend());
        const uint32_t gid = NewGroup(std::move(back_to_front));
        const auto at = std::find(up.begin(), up.end(), order[i]);
        if (at != up.end()) up_groups[static_cast<size_t>(at - up.begin())] = gid;
        else strip_.push_back(gid);
    }
    for (const uint32_t gid : up_groups) if (gid) stage_.push_back(gid);
    for (const uint32_t gid : strip_)
        if (Group* g = FindGroup(gid)) StashGroup(*g, p, now);
    return p;
}

Plan StageModel::Sync(const std::vector<LiveWindow>& live, WinId foreground, uint64_t now, bool desktop_front) {
    Plan p;
    const bool had_stage = !stage_.empty();
    std::unordered_set<WinId> alive;
    for (const auto& lw : live) alive.insert(lw.id);

    std::vector<WinId> gone;
    for (const auto& w : wins_) if (!alive.count(w.id)) gone.push_back(w.id);
    for (const WinId id : gone) RemoveWindow(id);

    std::vector<WinId> user_minimized, failed;
    std::vector<const LiveWindow*> fresh;
    WinId returned = 0;
    for (const auto& lw : live) {
        Win* w = FindWin(lw.id);
        if (!w) {
            // Minimised before we knew it: the Dock's, not ours.
            if (!lw.minimized && lw.id) fresh.push_back(&lw);
            continue;
        }
        w->fullscreen = lw.fullscreen;
        switch (w->state) {
        case State::OnStage:
        case State::Behind:
            if (lw.minimized && !desktop_front) user_minimized.push_back(lw.id);
            break;
        case State::Stashing:
            if (lw.minimized) w->state = State::Stashed;
            else if (now - w->since >= kSettleMs) failed.push_back(lw.id);
            break;
        case State::Stashed:
            if (!lw.minimized && (!returned || lw.id == foreground)) returned = lw.id;
            break;
        case State::Restoring:
            if (!lw.minimized) w->state = State::OnStage;
            else if (now - w->since >= kSettleMs) user_minimized.push_back(lw.id);
            break;
        }
    }

    // Minimised by the user: it goes to the Dock, as on the Mac.
    for (const WinId id : user_minimized) RemoveWindow(id);

    // Would not go down (hung, or it refuses): it stays where it really is, on the stage.
    for (const WinId id : failed) {
        if (Group* g = GroupContaining(id)) {
            EraseValue(g->windows, id);
            if (g->windows.empty()) DropGroup(g->id);
        }
        if (Win* w = FindWin(id)) w->state = State::OnStage;
        if (Group* s = StageGroup()) s->windows.push_back(id);
        else stage_.insert(stage_.begin(), NewGroup({id}));
    }

    if (returned) {
        // Alt+Tab, the Dock or the taskbar brought back a window we had tucked away: its group comes up, as a
        // pick would bring it.
        if (Win* w = FindWin(returned)) { w->state = State::Restoring; w->since = now; }
        if (Group* g = GroupContaining(returned)) Append(p, Join(g->id, now, returned, true));
    } else if (const Win* w = FindWin(foreground); w && w->state == State::Behind && now >= focus_settle_until_) {
        // A click on the fullscreen app left behind the stage.
        if (Group* g = GroupContaining(foreground)) Append(p, Join(g->id, now, foreground, true));
    } else if (now >= focus_settle_until_) {
        // The user moved between the stage's windows: that group is the most recent now (it is the last to go back).
        if (Group* g = GroupContaining(foreground); g && OnStage(g->id) && stage_.front() != g->id) {
            EraseValue(stage_, g->id);
            stage_.insert(stage_.begin(), g->id);
        }
    }

    // New windows, back to front so the front one ends up in front.
    for (auto it = fresh.rbegin(); it != fresh.rend(); ++it) {
        const LiveWindow& lw = **it;
        wins_.push_back(Win{lw.id, lw.app, State::OnStage, lw.fullscreen, now});
        Group* own = StageGroupForApp(lw.app);
        if (!stage_.empty() && lw.id == foreground && !own) {
            // The user opened it: its app comes up, with its waiting windows if it has any.
            uint32_t gid;
            if (Group* g = GroupForApp(lw.app, false)) { g->windows.push_back(lw.id); gid = g->id; }
            else gid = NewGroup({lw.id});
            Append(p, Join(gid, now, lw.id, true));
        } else if (own) {
            own->windows.push_back(lw.id);   // a second window of an app on the stage: it joins that app
        } else if (Group* s = StageGroup()) {
            s->windows.push_back(lw.id);     // opened beside the stage (a tool, in the background): it joins
        } else {
            stage_.insert(stage_.begin(), NewGroup({lw.id}));
        }
    }

    // The stage emptied (closed, or minimised by the user): the most recent waiting group comes forward.
    if (had_stage && stage_.empty() && !strip_.empty() && p.bring.empty() && !desktop_front) Append(p, Join(strip_.front(), now, 0, true));
    return p;
}

Plan StageModel::Switch(uint32_t group, uint64_t now) { return Join(group, now, 0, true); }

Plan StageModel::Solo(uint32_t group, uint64_t now) { return TakeAlone(group, now); }

Plan StageModel::Merge(uint32_t group, uint64_t now) {
    Plan p;
    if (OnStage(group) || !FindGroup(group)) return p;
    if (stage_.empty()) return Join(group, now, 0, false);
    if (seats_ > 1) return Join(group, now, 0, false);
    // One seat: the card's windows join the stage's group, so they go back together on the next pick.
    Group* g = FindGroup(group);
    BringGroup(*g, p, now);
    const std::vector<WinId> moved = g->windows;
    Group* s = StageGroup();
    s->windows.insert(s->windows.end(), moved.begin(), moved.end());
    DropGroup(group);
    return p;
}

Plan StageModel::Evict(uint32_t group, uint64_t now) {
    Plan p;
    if (!OnStage(group)) return p;
    SendBack(group, p, now);
    FocusFront(p);   // an empty stage is the desktop, as when its last window is dropped on the strip
    return p;
}

uint32_t StageModel::LockStage() {
    if (stage_.size() < 2) return 0;
    // Back to front as they stand: the stalest group's windows first, the most recent one's last (on top).
    std::vector<WinId> windows;
    for (auto it = stage_.rbegin(); it != stage_.rend(); ++it)
        if (const Group* g = FindGroup(*it)) windows.insert(windows.end(), g->windows.begin(), g->windows.end());
    const uint32_t keep = stage_.front();
    const std::vector<uint32_t> others(stage_.begin() + 1, stage_.end());
    for (const uint32_t id : others) DropGroup(id);
    if (Group* g = FindGroup(keep)) g->windows = std::move(windows);
    stage_.assign(1, keep);
    return keep;
}

bool StageModel::Split(uint32_t group) {
    Group* g = FindGroup(group);
    if (!g) return false;
    // One group per app, the app of the front window first; each keeps its windows' back-to-front order.
    std::vector<std::wstring> apps;
    for (auto it = g->windows.rbegin(); it != g->windows.rend(); ++it) {
        const std::wstring a = AppOf(*it);
        if (std::find(apps.begin(), apps.end(), a) == apps.end()) apps.push_back(a);
    }
    if (apps.size() < 2) return false;
    std::vector<std::vector<WinId>> parts(apps.size());
    for (const WinId w : g->windows) {
        const auto at = std::find(apps.begin(), apps.end(), AppOf(w));
        parts[static_cast<size_t>(at - apps.begin())].push_back(w);
    }
    g->windows = std::move(parts.front());   // the front app keeps the group (and its place)
    std::vector<uint32_t> added;
    for (size_t i = 1; i < parts.size(); ++i) added.push_back(NewGroup(std::move(parts[i])));
    for (std::vector<uint32_t>* list : {&stage_, &strip_}) {
        const auto at = std::find(list->begin(), list->end(), group);
        if (at != list->end()) list->insert(at + 1, added.begin(), added.end());
    }
    return true;
}

Plan StageModel::Detach(WinId window, uint64_t now) {
    Plan p;
    Win* w = FindWin(window);
    Group* cur = GroupContaining(window);
    if (!w || !cur || !OnStage(cur->id)) return p;
    EraseValue(cur->windows, window);
    const uint32_t cur_id = cur->id;
    const bool cur_empty = cur->windows.empty();
    const uint32_t ng = NewGroup({window});
    strip_.insert(strip_.begin(), ng);
    if (w->fullscreen) {
        w->state = State::Behind;
    } else {
        w->state = State::Stashing;
        w->since = now;
        p.stash.push_back(window);
    }
    if (cur_empty) DropGroup(cur_id);
    FocusFront(p);
    return p;
}

Plan StageModel::ReleaseAll() {
    Plan p;
    auto bring = [&](const Group& g) {
        for (const WinId id : g.windows)
            if (const Win* w = FindWin(id); w && w->state != State::OnStage) p.bring.push_back(id);
    };
    for (auto it = strip_.rbegin(); it != strip_.rend(); ++it)
        if (const Group* g = FindGroup(*it)) bring(*g);
    // The stage last, its most recent group on top.
    for (auto it = stage_.rbegin(); it != stage_.rend(); ++it)
        if (const Group* g = FindGroup(*it)) bring(*g);
    if (const Group* s = Stage(); s && !s->windows.empty()) p.focus = s->windows.back();
    Clear();
    return p;
}

Plan StageModel::ReleaseApp(const std::wstring& app, uint64_t now) {
    Plan p;
    std::vector<WinId> ids;
    for (const auto& w : wins_)
        if (w.app == app) {
            ids.push_back(w.id);
            if (w.state == State::Stashing || w.state == State::Stashed) p.bring.push_back(w.id);
        }
    const bool had_stage = !stage_.empty();
    for (const WinId id : ids) RemoveWindow(id);
    if (!p.bring.empty()) p.focus = p.bring.back();
    // Its windows were the whole stage: the most recent card comes forward instead of an empty desktop.
    if (had_stage && stage_.empty() && p.bring.empty() && !strip_.empty()) Append(p, Join(strip_.front(), now, 0, true));
    return p;
}

void StageModel::Clear() {
    groups_.clear();
    strip_.clear();
    wins_.clear();
    stage_.clear();
}

const Group* StageModel::Stage() const noexcept {
    if (stage_.empty()) return nullptr;
    return Find(stage_.front());
}

bool StageModel::OnStage(uint32_t group) const noexcept { return group && Contains(stage_, group); }

uint32_t StageModel::NextOut() const noexcept {
    return !stage_.empty() && stage_.size() >= seats_ ? stage_.back() : 0;
}

const Group* StageModel::Find(uint32_t group) const noexcept {
    for (const auto& g : groups_) if (g.id == group) return &g;
    return nullptr;
}

const Group* StageModel::GroupOf(WinId window) const noexcept {
    for (const auto& g : groups_) if (Contains(g.windows, window)) return &g;
    return nullptr;
}

bool StageModel::Managed(WinId window) const noexcept { return FindWin(window) != nullptr; }

bool StageModel::Stashed(WinId window) const noexcept {
    const Win* w = FindWin(window);
    return w && (w->state == State::Stashing || w->state == State::Stashed);
}

bool StageModel::Fullscreen(WinId window) const noexcept {
    const Win* w = FindWin(window);
    return w && w->fullscreen;
}

std::wstring StageModel::AppOf(WinId window) const {
    const Win* w = FindWin(window);
    return w ? w->app : std::wstring();
}

}  // namespace pulse::desktop::stage
