// Run the actual This PC enumeration and its asynchronous media probes; only
// replace the OS drive/media responses. No user device or mount is touched.
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <thread>

namespace {
constexpr DWORD Bit(wchar_t letter) { return 1ul << (letter - L'A'); }
std::atomic<DWORD> fixture_logical{Bit(L'E') | Bit(L'F') | Bit(L'G')};
std::atomic<DWORD> optical_error{ERROR_NOT_READY};
HANDLE entered = nullptr, resume_probe = nullptr;
std::atomic<bool> hold_e{false};
DWORD WINAPI Logical() { return fixture_logical; }
UINT WINAPI Type(LPCWSTR root) {
    return root[0] == L'F' ? DRIVE_CDROM : (root[0] == L'E' ? DRIVE_REMOVABLE : DRIVE_FIXED);
}
BOOL WINAPI Volume(LPCWSTR root, LPWSTR name, DWORD, LPDWORD, LPDWORD, LPDWORD, LPWSTR, DWORD) {
    if (root[0] == L'E' && hold_e) {
        SetEvent(entered);
        WaitForSingleObject(resume_probe, 5000);
    }
    const DWORD error = root[0] == L'F' ? optical_error.load() :
        (root[0] == L'G' ? ERROR_ACCESS_DENIED : ERROR_SUCCESS);
    if (error) { SetLastError(error); return FALSE; }
    if (name) wcscpy_s(name, MAX_PATH, L"Fixture");
    return TRUE;
}
BOOL WINAPI Space(LPCWSTR, PULARGE_INTEGER, PULARGE_INTEGER, PULARGE_INTEGER) { return FALSE; }
DWORD WINAPI Device(LPCWSTR, LPWSTR, DWORD) { return 0; }
}
#define GetLogicalDrives Logical
#define GetDriveTypeW Type
#define GetVolumeInformationW Volume
#define GetDiskFreeSpaceExW Space
#define QueryDosDeviceW Device
#include "../fs/drive_presence.h"
#include "../fs/fs_enum.cpp"
#undef QueryDosDeviceW
#undef GetDiskFreeSpaceExW
#undef GetVolumeInformationW
#undef GetDriveTypeW
#undef GetLogicalDrives

DWORD List() {
    std::vector<pulse::fs::DirEntry> entries;
    pulse::fs::EnumerateDirectory({}, entries);
    DWORD mask = 0;
    for (const auto& row : entries) mask |= pulse::fs::DriveLetterBit(row.full_path);
    return mask;
}

int main() {
    using namespace pulse::fs;
    bool pass = true;
    auto check = [&](bool ok, const char* what) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
        pass &= ok;
    };
    const DWORD e = Bit(L'E'), f = Bit(L'F'), g = Bit(L'G');
    DWORD sidebar = 0;
    const auto collect = [&](const wchar_t* root, const wchar_t*, UINT) { sidebar |= DriveLetterBit(root); };
    check(EnumerateSidebarDriveRoots(collect) == f && sidebar == (e | g),
          "sidebar omits empty disc but remembers its slot and keeps access-denied disk");
    fixture_logical = 0;
    bool failed = false;
    try { EnumerateSidebarDriveRoots(collect); } catch (const std::runtime_error&) { failed = true; }
    check(failed && !DriveTopologyChanged(sidebar, f), "failed logical-drive query cannot evict every tab");
    fixture_logical = e | f | g;
    check(List() == (e | g), "empty optical media hidden; access-denied fixed drive preserved");
    check(!DriveTopologyChanged(e | g, f), "routine tick does not rebuild for an unchanged empty tray");
    optical_error = ERROR_NO_MEDIA_IN_DRIVE;
    check(List() == (e | g), "explicit no-media status hidden");
    optical_error = ERROR_ACCESS_DENIED;
    check(List() == (e | f | g), "access denied is not an empty optical drive");
    sidebar = 0;
    check(EnumerateSidebarDriveRoots(collect) == f && sidebar == (e | f | g),
          "sidebar preserves an optical volume with access denied");
    optical_error = ERROR_SUCCESS;
    check(List() == (e | f | g), "inserted disc enumerated");
    check(DriveTopologyChanged(e | g, f), "poll catches optical insertion after an early generic event");

    entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    resume_probe = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    hold_e = true;
    DWORD late = 0;
    std::thread read([&] { late = List(); });
    check(WaitForSingleObject(entered, 3000) == WAIT_OBJECT_0, "worker reached old USB volume probe");
    auto& presence = ProcessDrivePresence();
    presence.Notify(e, 0);
    SetEvent(resume_probe);
    read.join();
    hold_e = false;
    CloseHandle(resume_probe);
    CloseHandle(entered);
    check(late == (f | g), "in-flight enumeration does not republish a removed USB drive");
    presence.Reconcile(e | f | g, f | g);
    check(List() == (f | g), "successful eject hides stale logical letter until confirmed absent");
    fixture_logical = f | g;
    check(DriveTopologyChanged(e | f | g, f), "poll catches USB removal after an early generic event");
    presence.Reconcile(f | g, f | g);
    presence.Notify(e, 0); // Duplicate completion after the OS removal.
    fixture_logical = e | f | g;
    presence.Reconcile(e | f | g, f | g);
    check(List() == (e | f | g), "generic remove and return reuses letter even without arrival mask");
    presence.Reconcile(e | g, e | f | g);
    check(List() == (e | g), "generic disappearance suppresses stale This PC listings");
    presence.Notify(0, f);
    check(List() == (e | f | g), "explicit arrival restores optical slot");
    return pass ? 0 : 1;
}
