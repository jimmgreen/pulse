// stage_model.h - 台前调度 rules: which windows are on the stage, which groups wait in the strip, and
// what to do when the user or an app changes that. Pure: windows are numbers here, so every rule runs in
// tests without a desktop. The host's catalog feeds it the managed windows; its plans are carried out by
// the switcher (minimise / restore / raise) and drawn by the strip.
//
// Lessons from other Stage Manager ports, kept as rules here:
// - A focus change alone never swaps the stage (a launcher or a popup taking focus must not tuck the
//   user's app away). The stage changes on a card click, on the user bringing back a window we tucked
//   away (Alt+Tab, the Dock), on a new window the user opened, or on a click on a fullscreen app left
//   behind the stage.
// - A window we asked to minimise is not "brought back" just because it has not gone down yet: each
//   window remembers whether we are stashing or restoring it, and only a settled state counts.
// - A window the user minimised himself belongs to the Dock, not to the strip.
// - A fullscreen window (AutoCAD, a game) is never minimised; it stays where it is, behind the stage.
//
// Seats: Windows users work in two or three apps at once, so the stage holds up to `Seats()` groups, the most
// recently used first. A pick brings its card up next to them; only a full stage sends one group back, the one
// used longest ago. One seat is the Mac's rule: a pick swaps the whole stage.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pulse::desktop::stage {

using WinId = uintptr_t;   // an HWND as a number

// A managed window as the catalog sees it now.
struct LiveWindow {
    WinId id = 0;
    std::wstring app;          // the Dock's app key: one app's windows go up and down together
    bool minimized = false;    // iconic now
    bool fullscreen = false;   // fills its monitor: never minimised, only left behind the stage
};

// What to carry out. `stash` windows are minimised without activation; `bring` windows come up in order
// (back to front: restored when minimised, raised otherwise); `focus` is then activated.
struct Plan {
    std::vector<WinId> stash;
    std::vector<WinId> bring;
    WinId focus = 0;
    bool Empty() const noexcept { return stash.empty() && bring.empty() && focus == 0; }
};

struct Group {
    uint32_t id = 0;
    std::vector<WinId> windows;   // back to front, as they stood when last on the stage
};

class StageModel {
public:
    static constexpr uint64_t kSettleMs = 2000;    // a stash or restore not seen by then has failed
    // After a switch the old foreground keeps the focus for a moment; a fullscreen app left behind must not
    // read that as "clicked" and take the stage straight back.
    static constexpr uint64_t kFocusSettleMs = 800;
    static constexpr size_t kMaxSeats = 4;

    // How many groups the stage holds (1 .. kMaxSeats). Fewer than are up now: the ones used longest ago go back.
    Plan SetSeats(size_t seats, uint64_t now);
    size_t Seats() const noexcept { return seats_; }

    // 台前调度 turns on: the foreground window's app stays, and the apps just behind it while seats are left;
    // every other app goes to the strip, the most recently used first (the z-order). Windows already minimised
    // stay the Dock's.
    Plan Arrange(const std::vector<LiveWindow>& live, WinId foreground, uint64_t now);
    // Every later change. `live` lists every managed window front to back, minimised ones included.
    // `desktop_front`: the desktop itself is in front (Win+D, Win+M, 显示桌面): the stage's windows went down
    // with everything else, which is not the user putting them away; they stay the stage and nothing refills it.
    Plan Sync(const std::vector<LiveWindow>& live, WinId foreground, uint64_t now, bool desktop_front = false);
    Plan Switch(uint32_t group, uint64_t now);     // a card was picked: up on the stage, the stalest group back when full
    Plan Solo(uint32_t group, uint64_t now);       // only this group on the stage (Ctrl+click, 只看它)
    // A card dropped on the stage (Shift+click): it joins and nobody goes back. One seat: it joins the stage's group.
    Plan Merge(uint32_t group, uint64_t now);
    Plan Evict(uint32_t group, uint64_t now);      // a stage group sent back to the strip (the stage bar's ×)
    // 锁成组合: every group on the stage becomes one (one seat; up and back together). Returns its id, 0 when the
    // stage holds fewer than two groups. Nothing moves on the screen.
    uint32_t LockStage();
    // 拆开组合: a group of several apps becomes one group per app, in its place (on the stage: no seat check, nothing
    // moves; in the strip: where its card was). False when it holds only one app.
    bool Split(uint32_t group);
    Plan Detach(WinId window, uint64_t now);       // a stage window was dropped on the strip
    Plan ReleaseAll();                             // 台前调度 turns off: everything we tucked away comes back
    // An app left out of 台前调度 from now on: its windows we tucked away come back and the model forgets it.
    Plan ReleaseApp(const std::wstring& app, uint64_t now);
    void Clear();

    const Group* Stage() const noexcept;           // the stage group used most recently
    // Every group on the stage, most recently used first.
    const std::vector<uint32_t>& StageGroups() const noexcept { return stage_; }
    bool OnStage(uint32_t group) const noexcept;
    // The group a pick would send back now (the stage is full), else 0.
    uint32_t NextOut() const noexcept;
    const Group* Find(uint32_t group) const noexcept;
    const Group* GroupOf(WinId window) const noexcept;
    // Every waiting group, most recent first.
    const std::vector<uint32_t>& Strip() const noexcept { return strip_; }
    bool Managed(WinId window) const noexcept;
    bool Stashed(WinId window) const noexcept;     // we asked it down (done or on its way)
    bool Fullscreen(WinId window) const noexcept;
    std::wstring AppOf(WinId window) const;

private:
    enum class State : uint8_t { OnStage, Behind, Stashing, Stashed, Restoring };
    struct Win {
        WinId id = 0;
        std::wstring app;
        State state = State::OnStage;
        bool fullscreen = false;
        uint64_t since = 0;   // when the current stash / restore was asked
    };

    Win* FindWin(WinId id) noexcept;
    const Win* FindWin(WinId id) const noexcept;
    Group* FindGroup(uint32_t id) noexcept;
    Group* GroupContaining(WinId id) noexcept;
    Group* StageGroup() noexcept { return stage_.empty() ? nullptr : FindGroup(stage_.front()); }
    uint32_t NewGroup(std::vector<WinId> windows);
    void DropGroup(uint32_t id);
    void RemoveWindow(WinId id);
    void StashGroup(Group& g, Plan& plan, uint64_t now);
    void BringGroup(Group& g, Plan& plan, uint64_t now, WinId focus = 0);
    void SendBack(uint32_t group, Plan& plan, uint64_t now);   // off the stage, first in the strip
    void FocusFront(Plan& plan);                               // the focus to the most recent stage group
    // Up on the stage. `evict`: a full stage sends its stalest group back first (else it just grows).
    Plan Join(uint32_t group, uint64_t now, WinId focus, bool evict);
    Plan TakeAlone(uint32_t group, uint64_t now, WinId focus = 0);   // every other stage group goes back
    Group* GroupForApp(const std::wstring& app, bool stage_first) noexcept;
    Group* StageGroupForApp(const std::wstring& app) noexcept;

    std::vector<Group> groups_;
    std::vector<uint32_t> strip_;
    std::vector<Win> wins_;
    std::vector<uint32_t> stage_;   // most recently used first
    size_t seats_ = 1;
    uint32_t next_ = 1;
    uint64_t focus_settle_until_ = 0;
};

}  // namespace pulse::desktop::stage
