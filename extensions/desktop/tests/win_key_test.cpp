// The Windows key for the Dock: Win + 1..9, the Windows key alone, and which Dock icon a number means.
#include "host/live/win_key.h"
#include "ipc/widget_prefs.h"

#include <cstdio>
#include <vector>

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

struct Keys {
    live::WinKeyState s;
    bool numbers = true, alone = true;
    // The system's view of the Windows key: down from its press until its release has gone through.
    bool win_down = false;
    live::WinKeyAction Ev(DWORD vk, bool down, bool modified = false, bool pass = false, bool injected = false) {
        const live::WinKeyAction a = live::StepWinKey(s, vk, down, win_down, pass, modified, injected, numbers, alone);
        if (live::IsWindowsKey(vk) && !injected) win_down = down;
        return a;
    }
};

int main() {
    {   // Win + 3: the digit is ours, the release is masked (no Start menu), Dock app 3.
        Keys k;
        auto a = k.Ev(VK_LWIN, true);
        Check(!a.swallow && a.notify < 0, "Windows key down passes");
        a = k.Ev('3', true);
        Check(a.swallow && a.notify == 3, "Win + 3 is taken");
        a = k.Ev('3', true);
        Check(a.swallow && a.notify < 0, "its auto-repeat is swallowed without opening again");
        a = k.Ev('3', false);
        Check(a.swallow && a.notify < 0, "its release is swallowed");
        a = k.Ev(VK_LWIN, false);
        Check(a.mask_release && a.notify < 0, "the Windows key release is masked, no Start menu, no reveal");
        Check(k.s.key == 0 && k.s.digit == 0, "state is clear");
    }
    {   // Win + 1 then Win + 2 while still holding it.
        Keys k;
        k.Ev(VK_RWIN, true);
        Check(k.Ev('1', true).notify == 1, "Win + 1");
        k.Ev('1', false);
        Check(k.Ev('2', true).notify == 2, "then Win + 2 with the key still held");
        k.Ev('2', false);
        Check(k.Ev(VK_RWIN, false).mask_release, "right Windows key masked too");
    }
    {   // The Windows key alone: reported (the Start menu opens as usual, nothing is masked).
        Keys k;
        k.Ev(VK_LWIN, true);
        k.Ev(VK_LWIN, true);   // auto-repeat
        const auto a = k.Ev(VK_LWIN, false);
        Check(a.notify == 0 && !a.mask_release && !a.swallow, "Windows key alone: reported, release passes");
        k.alone = false;
        k.Ev(VK_LWIN, true);
        Check(k.Ev(VK_LWIN, false).notify < 0, "not reported when the reveal is off");
    }
    {   // Other combinations stay Windows'.
        Keys k;
        k.Ev(VK_LWIN, true);
        Check(!k.Ev('E', true).swallow, "Win + E passes");
        k.Ev('E', false);
        Check(!k.Ev('1', true).swallow, "a digit after another key is Windows' too");
        k.Ev('1', false);
        const auto a = k.Ev(VK_LWIN, false);
        Check(a.notify < 0 && !a.mask_release, "no reveal after a combination, nothing masked");
    }
    {   // Modifiers: Win + Shift + 1 (and Ctrl, Alt) are Windows' own.
        Keys k;
        k.Ev(VK_LWIN, true);
        Check(!k.Ev('1', true, true).swallow, "Win + Shift + 1 passes");
        k.Ev('1', false);
        Check(!k.Ev(VK_LWIN, false).mask_release, "release not masked");
        Keys m;
        m.Ev(VK_LWIN, true, true);   // Ctrl held before the Windows key
        Check(!m.Ev('2', true).swallow, "Ctrl + Win + 2 passes");
    }
    {   // Elevated window or the Start menu in front: hands off.
        Keys k;
        k.Ev(VK_LWIN, true, false, true);
        Check(!k.Ev('4', true).swallow, "pass-through: Win + 4 is Windows'");
        k.Ev('4', false);
        Check(k.Ev(VK_LWIN, false).notify < 0, "pass-through: no reveal");
    }
    {   // Win + 0 and digits off.
        Keys k;
        k.Ev(VK_LWIN, true);
        Check(!k.Ev('0', true).swallow, "Win + 0 stays Windows'");
        Keys off;
        off.numbers = false;
        off.Ev(VK_LWIN, true);
        Check(!off.Ev('5', true).swallow, "numbers off: Win + 5 passes");
        off.Ev('5', false);
        Check(!off.Ev(VK_LWIN, false).mask_release, "numbers off: nothing masked");
    }
    {   // Injected keys (our own placeholder, other tools) are left alone.
        Keys k;
        Check(k.Ev(VK_LWIN, true, false, false, true).notify < 0 && k.s.key == 0, "an injected Windows key is ignored");
        k.Ev(VK_LWIN, true);
        Check(!k.Ev('6', true, false, false, true).swallow, "an injected digit is not taken");
    }
    {   // A missed release (the hook was skipped): the next press starts fresh.
        Keys k;
        k.Ev(VK_LWIN, true);
        k.Ev('7', true);
        k.Ev('7', false);
        k.win_down = false;    // released while we were not called
        Check(!k.Ev('8', true).swallow && k.s.key == 0, "a lost Windows key resets: plain 8 passes");
        k.Ev('8', false);
        k.Ev(VK_LWIN, true);
        Check(k.Ev(VK_LWIN, false).notify == 0, "and the next tap is the Windows key alone again");
    }
    {   // Typing a digit right after Win + 1 is not swallowed.
        Keys k;
        k.Ev(VK_LWIN, true);
        k.Ev('1', true);
        k.Ev(VK_LWIN, false);   // Windows key up before the digit
        Check(k.Ev('1', false).swallow, "the digit's late release is still ours");
        Check(!k.Ev('1', true).swallow, "a new press of it is typing");
    }

    {   // Which icon a number means: apps only, left to right.
        const std::vector<live::DockNumberItem> items = {
            {true, false},    // 0 Explorer
            {true, false},    // 1 Edge
            {false, false},   // 2 divider
            {true, true},     // 3 closing ghost
            {true, false},    // 4 WeChat (running, not pinned)
            {false, false},   // 5 folder
            {true, false},    // 6 QQ
            {false, false},   // 7 trash
        };
        Check(live::DockItemForNumber(items.data(), items.size(), 1) == 0, "1: first app");
        Check(live::DockItemForNumber(items.data(), items.size(), 2) == 1, "2: second app");
        Check(live::DockItemForNumber(items.data(), items.size(), 3) == 4, "3: skips the divider and the ghost");
        Check(live::DockItemForNumber(items.data(), items.size(), 4) == 6, "4: skips the folder");
        Check(live::DockItemForNumber(items.data(), items.size(), 5) == -1, "5: no fifth app");
        Check(live::DockItemForNumber(items.data(), items.size(), 0) == -1, "0: nothing");
        Check(live::DockItemForNumber(nullptr, 0, 1) == -1, "empty Dock");
    }
    {   // Windows' Start menu processes.
        Check(live::IsSystemStartMenuProcessName(L"C:\\Windows\\SystemApps\\X\\StartMenuExperienceHost.exe"), "Start menu host");
        Check(live::IsSystemStartMenuProcessName(L"searchhost.exe"), "search, any case");
        Check(!live::IsSystemStartMenuProcessName(L"C:\\Windows\\explorer.exe"), "Explorer is not");
        Check(!live::IsSystemStartMenuProcessName(L"MyStartMenuExperienceHost.exe"), "a longer name is not");
        Check(!live::IsSystemStartMenuWindow(nullptr), "no window");
    }
    {   // The setting rides at the end of the Dock string; old strings keep it on.
        pd::DockPrefs d;
        Check(d.win_numbers, "default on");
        pd::DockPrefs old;
        Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,1,0,0", old) && old.win_numbers, "older string: on");
        d.win_numbers = false;
        pd::DockPrefs back;
        Check(pd::DecodeDockPrefs(pd::EncodeDockPrefs(d), back) && back == d && !back.win_numbers, "round trip off");
    }

    std::printf("win_key_test: %d/%d passed\n", g_total - g_fail, g_total);
    return g_fail ? 1 : 0;
}
