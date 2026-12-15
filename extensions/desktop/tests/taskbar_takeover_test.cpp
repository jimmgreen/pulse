// taskbar_takeover_test.cpp - The Dock's crash-safe hold on the Windows taskbar (desktop_takeover_record.h):
// the ownership record keeps the user's original state across a host restart, a dead owner is recognised,
// a guard only restores for its own host, isolated recovery never reaches the live taskbar, and the Dock
// preference that turns it on survives older encodings. Runs on an isolated HKCU key; the real taskbar is
// never hidden or shown by this test.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "desktop_takeover_record.h"
#include "ipc/widget_prefs.h"

#include <cstdio>
#include <string>

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool cond, const char* name) {
    std::printf("[%s] %s\n", cond ? "PASS" : "FAIL", name);
    ++(cond ? g_pass : g_fail);
}

constexpr DWORD kDeadPid = 0xFFFFFFFCu;  // far above any real process id: never alive

void TestOwnershipRecord(const wchar_t* key) {
    using namespace desktop_takeover;
    Check(!ReadTaskbarRecord(key).hidden, "fresh key holds no taskbar record");

    const uint32_t user_state = ABS_ALWAYSONTOP;  // the user keeps the taskbar always shown
    Check(RecordTaskbarOwnership(GetCurrentProcessId(), user_state, key), "ownership record is written");
    TaskbarRecord r = ReadTaskbarRecord(key);
    Check(r.hidden && r.owner_pid == GetCurrentProcessId() && r.prev_state == user_state,
          "record holds hidden, owner pid and the user's original state");

    // A host restarted after a crash finds the taskbar already auto-hiding (the dead host set it): the
    // original state must survive, or restoring would leave auto-hide on for good.
    Check(RecordTaskbarOwnership(kDeadPid, ABS_AUTOHIDE | ABS_ALWAYSONTOP, key), "re-taking writes the new owner");
    r = ReadTaskbarRecord(key);
    Check(r.owner_pid == kDeadPid && r.prev_state == user_state,
          "re-taking a still-hidden taskbar keeps the user's original state");

    ClearTaskbarRecord(key);
    r = ReadTaskbarRecord(key);
    Check(!r.hidden && r.owner_pid == 0, "clearing drops the debt");
    Check(RecordTaskbarOwnership(GetCurrentProcessId(), ABS_AUTOHIDE, key) &&
              ReadTaskbarRecord(key).prev_state == ABS_AUTOHIDE,
          "after a clean restore the next take records the then-current state again");
    ClearTaskbarRecord(key);
}

void TestOrphanAndGuardDecisions() {
    using namespace desktop_takeover;
    TaskbarRecord live{true, ABS_ALWAYSONTOP, GetCurrentProcessId()};
    TaskbarRecord dead{true, ABS_ALWAYSONTOP, kDeadPid};
    TaskbarRecord none{false, ABS_ALWAYSONTOP, kDeadPid};
    Check(!TaskbarRecordOrphaned(live), "a live owner's taskbar is not orphaned");
    Check(TaskbarRecordOrphaned(dead), "a dead owner's hidden taskbar is orphaned");
    Check(!TaskbarRecordOrphaned(none), "nothing is owed once the record is cleared");
    Check(TaskbarGuardShouldRestore(dead, kDeadPid), "the guard restores for its own dead host");
    Check(!TaskbarGuardShouldRestore(dead, 1234u), "the guard leaves a taskbar a restarted host has re-taken");
    Check(!TaskbarGuardShouldRestore(none, kDeadPid), "the guard does nothing after a clean exit");
    Check(!TaskbarGuardShouldRestore(dead, 0u), "a guard without a host pid never restores");
    Check(IsTaskbarWindowClass(L"Shell_TrayWnd") && IsTaskbarWindowClass(L"Shell_SecondaryTrayWnd") &&
              !IsTaskbarWindowClass(L"Progman") && !IsTaskbarWindowClass(nullptr),
          "primary and secondary taskbars are recognised, nothing else");
}

void TestIsolatedRecoveryLeavesLiveTaskbar(const wchar_t* key) {
    using namespace desktop_takeover;
    // allow_live_desktop=false is the isolated mode: it must never reach Explorer, so the record stays.
    RecordTaskbarOwnership(kDeadPid, ABS_ALWAYSONTOP, key);
    RecordActive(kDeadPid, false, L"C:\\Temp\\mock_snap.json", key);
    const bool recovered = RecoverOrphanedTakeover(true, key, false);
    Check(recovered && !ReadState(key).active, "isolated recovery still clears the orphaned takeover");
    Check(ReadTaskbarRecord(key).hidden, "isolated recovery leaves the live taskbar alone");
    ClearTaskbarRecord(key);
}

void TestDockPreference() {
    namespace pd = pulse::desktop;
    pd::DockPrefs d{};
    Check(d.hide_taskbar, "hiding the taskbar is on by default with the Dock");
    pd::DockPrefs legacy{};  // as DesktopPrefs::FromJson decodes: onto the defaults
    Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1", legacy) && legacy.hide_taskbar,
          "an older 8-field Dock encoding keeps the default (taskbar hidden)");
    pd::DockPrefs off{};
    off.hide_taskbar = false;
    Check(pd::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1", off) && !off.hide_taskbar,
          "an older encoding never overrides a choice already made");
    d.hide_taskbar = false;
    pd::DockPrefs back{};
    Check(pd::DecodeDockPrefs(pd::EncodeDockPrefs(d), back) && !back.hide_taskbar && back == d,
          "turning it off survives the encoding round trip");
}

} // namespace

int main() {
    const std::wstring key = L"Software\\Pulse\\DesktopTakeover_TaskbarTest_" + std::to_wstring(GetCurrentProcessId());
    desktop_takeover::ClearActive(key.c_str(), true);
    TestOwnershipRecord(key.c_str());
    TestOrphanAndGuardDecisions();
    TestIsolatedRecoveryLeavesLiveTaskbar(key.c_str());
    TestDockPreference();
    desktop_takeover::ClearActive(key.c_str(), true);
    HKEY probe = nullptr;
    const bool cleaned = RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_READ, &probe) != ERROR_SUCCESS;
    if (probe) RegCloseKey(probe);
    Check(cleaned, "isolated test key removed");
    std::printf("=== taskbar takeover: %d PASSED, %d FAILED ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
