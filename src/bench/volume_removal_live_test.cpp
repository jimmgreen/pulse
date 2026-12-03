#include "../app/app_internal.h"
#include "../app/drive_eject_ui.h"
#include "volume_removal_worker_check.h"
#include <dbt.h>
#include <filesystem>
#include <fstream>

namespace pulse {
bool StageVolumeEjectCompletionForTest(AppState&, const std::wstring&);
namespace {
template<class Predicate> bool PumpUntil(Predicate ready, DWORD timeout = 12000) {
    const auto end = GetTickCount64() + timeout;
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (ready()) return true;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
    } while (GetTickCount64() < end);
    return ready();
}

bool HasRow(const app::Tab& tab, const std::wstring& name) {
    if (tab.snapshot) for (const auto& row : *tab.snapshot) if (row.name == name) return true;
    return false;
}

bool SidebarHas(AppState& state, const std::wstring& root) {
    const auto vm = BuildVm(state, false);
    for (const auto& group : vm.sidebar) for (const auto& row : group.items)
        if (row.is_drive && !_wcsicmp(fs::NormalizePath(row.path).c_str(), fs::NormalizePath(root).c_str())) return true;
    return false;
}

void SendVolume(HWND host, WPARAM event, const std::wstring& root, WORD flags = 0) {
    DEV_BROADCAST_VOLUME packet{};
    packet.dbcv_size = sizeof(packet);
    packet.dbcv_devicetype = DBT_DEVTYP_VOLUME;
    packet.dbcv_unitmask = 1ul << (towupper(root[0]) - L'A');
    packet.dbcv_flags = flags;
    SendMessageW(host, WM_DEVICECHANGE, event, reinterpret_cast<LPARAM>(&packet));
}
} // namespace

int RunVolumeRemovalLiveTest(AppState& state, const wchar_t* report) {
    namespace files = std::filesystem;
    const HWND host = ServiceWindow(state);
    DWORD owner = 0;
    GetWindowThreadProcessId(host, &owner);
    if (!state.isolatedTest || !host || owner != GetCurrentProcessId()) return 2;
    std::ofstream log{files::path(report)};
    if (!log) return 2;
    int failed = 0;
    const auto check = [&](bool ok, const char* message) {
        log << (ok ? "[PASS] " : "[FAIL] ") << message << std::endl;
        if (!ok) ++failed;
        return ok;
    };
    if (!check(!IsWindowVisible(state.hwnd), "isolated Pulse window is hidden")) return 2;
    wchar_t data[32768]{};
    const DWORD n = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", data, ARRAYSIZE(data));
    if (!n || n >= ARRAYSIZE(data)) return 2;
    const files::path fixture = files::path(data) / (L"volume-test-" + std::to_wstring(GetCurrentProcessId()) +
        L"-" + std::to_wstring(GetTickCount64()));
    const auto real_root = fixture.root_path().wstring();
    const auto real_key = fs::NormalizePath(real_root);
    if (real_root.size() != 3 || !files::create_directory(fixture)) return 2;
    const std::wstring keep = L"unrelated-file.txt";
    { std::ofstream file(fixture / keep); file << "actual filesystem enumeration fixture"; }
    OpenTabAt(state, fixture.wstring());
    auto* other = ActiveTab(state);
    if (!check(other && PumpUntil([&] { return !other->loading && HasRow(*other, keep); }),
               "ordinary tab enumerates the real isolated fixture")) return 2;
    other->SelectOnly(0);
    if (!check(PumpUntil([&] { return SidebarHas(state, real_root); }),
               "initial asynchronous sidebar inventory includes the real fixture drive")) return 2;
    if (!check(PumpUntil([&] { return state.watches.Armed(fixture.wstring()); }),
               "real directory change read is pending on the isolated folder")) return 2;
    SendVolume(host, DBT_DEVICEREMOVEPENDING, real_root);
    check(!state.watches.Armed(fixture.wstring()) && HasRow(*other, keep) && other->selected_index == 0 &&
          SidebarHas(state, real_root), "external pending removal retires the watch without discarding files or selection");
    bool closed = false;
    if (!state.watches.Armed(fixture.wstring())) {
        // The watch was already retired by the message. Its shared completion
        // is fulfilled only after the OS handle and pending read are closed.
        auto retired = state.watches.SuspendVolume(real_root);
        closed = !retired.empty() && std::all_of(retired.begin(), retired.end(), [](const auto& done) {
            return done.valid() && done.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        });
    }
    check(closed, "already-retired directory worker actually closes its Windows handles");
    SyncVisibleWatches(state);
    check(!state.watches.Armed(fixture.wstring()),
          "ordinary watch synchronization does not rearm during external dismount");
    SendVolume(host, DBT_DEVICEQUERYREMOVEFAILED, real_root);
    check(PumpUntil([&] { return state.watches.Armed(fixture.wstring()); }),
          "a failed external dismount restores the real directory change read");
    const auto abandoned_at = GetTickCount64();
    SendVolume(host, DBT_DEVICEREMOVEPENDING, real_root);
    const bool restored = !state.watches.Armed(fixture.wstring()) &&
        PumpUntil([&] { return state.watches.Armed(fixture.wstring()); }, 25000);
    const auto elapsed = GetTickCount64() - abandoned_at;
    log << "Unacknowledged removal recovery, elapsed_ms=" << elapsed << std::endl;
    check(restored && elapsed >= 15000,
          "an abandoned dismount with no Windows failure broadcast eventually resumes watching");
    const std::wstring stale_label = L"previous-inventory-label";
    for (auto& row : state.sidebar.drives)
        if (!_wcsicmp(row.path.c_str(), real_key.c_str())) row.label = stale_label;

    const DWORD letters = GetLogicalDrives();
    wchar_t absent = L'Z';
    while (absent >= L'D' && (letters & (1ul << (absent - L'A')))) --absent;
    if (!letters || absent < L'D') return 2;
    std::wstring offline = L"Z:\\"; offline[0] = absent;
    // Model only the pre-unplug view that a physical device would have provided.
    // Never mount a volume, occupy a session drive letter, or eject anything.
    const std::wstring old_name = L"old-medium-only.txt";
    auto seed = [&](const std::wstring& path) {
        auto* tab = state.window_tabs.NewTab(path).ActiveFolder();
        fs::DirEntry row{};
        row.name = old_name;
        row.full_path = (files::path(path) / old_name).wstring();
        tab->SetSnapshot(std::make_shared<const std::vector<fs::DirEntry>>(std::vector{row}));
        return tab;
    };
    auto* background = seed(offline + L"nested");
    auto* active = seed(offline);
    BindCurrentLayout(state);
    app::SidebarEntry drive{};
    drive.is_drive = true; drive.drive_type = DRIVE_REMOVABLE;
    drive.path = fs::NormalizePath(offline); drive.label = L"Isolated removable fixture";
    state.sidebar.drives.push_back(std::move(drive));
    check(ActiveTab(state) == active && HasRow(*active, old_name) && HasRow(*background, old_name) &&
          SidebarHas(state, offline), "active root, background subfolder and rendered sidebar expose the mounted fixture");
    SendVolume(host, DBT_DEVICEREMOVECOMPLETE, offline);
    check(!SidebarHas(state, offline), "removal hides the drive from the rendered sidebar before returning");
    check(!HasRow(*active, old_name) && !HasRow(*background, old_name),
          "the same notification clears stale files in both active and background folders");
    check(CheckStaleVolumeResults(state, offline, *active, *background, *other),
          "late worker results cannot republish removed directories or drive rows; unrelated subscription is preserved");
    check(fs::NormalizePath(other->current_path) == fs::NormalizePath(fixture.wstring()) && HasRow(*other, keep) && other->selected_index == 0,
          "unrelated folder keeps its path, real file and selection");
    check(PumpUntil([&] {
        for (const auto& row : state.sidebar.drives)
            if (!_wcsicmp(row.path.c_str(), real_key.c_str())) return row.label != stale_label;
        return false;
    }), "a new background drive inventory replaced the old fixture-volume label");
    check(!SidebarHas(state, offline) && !HasRow(*active, old_name) && !HasRow(*background, old_name),
          "background updates do not resurrect the removed volume or its files");

    // Real file enumeration after re-arrival. Only this process receives the
    // synthetic media event; the actual filesystem remains mounted throughout.
    SendVolume(host, DBT_DEVICEREMOVECOMPLETE, real_root, DBTF_MEDIA);
    check(!SidebarHas(state, real_root) && !HasRow(*other, keep), "media-only removal hides the old drive and listing");
    std::wstring fresh = L"new-medium-only.txt";
    std::error_code ec;
    const bool deleted = files::remove(fixture / keep, ec);
    { std::ofstream file(fixture / fresh); file << "fresh enumeration after arrival"; }
    check(deleted && !ec && files::exists(fixture / fresh), "fixture contents changed between the two notifications");
    SendVolume(host, DBT_DEVICEARRIVAL, real_root, DBTF_MEDIA);
    check(PumpUntil([&] { return SidebarHas(state, real_root); }), "arrival restores the drive through the asynchronous sidebar rebuild");
    OpenTabAt(state, fixture.wstring());
    auto* reopened = ActiveTab(state);
    check(reopened && !HasRow(*reopened, keep), "reopening never paints the old snapshot, even before the fresh listing arrives");
    check(reopened && PumpUntil([&] { return !reopened->loading && HasRow(*reopened, fresh) && !HasRow(*reopened, keep); }),
          "reopening after arrival enumerates only the new medium contents");

    SendVolume(host, DBT_DEVICEARRIVAL, offline);
    auto* before_completion = seed(offline);
    BindCurrentLayout(state);
    app::SidebarEntry again{};
    again.is_drive = true; again.drive_type = DRIVE_REMOVABLE;
    again.path = fs::NormalizePath(offline); again.label = L"Isolated eject result";
    state.sidebar.drives.push_back(std::move(again));
    if (!check(StageVolumeEjectCompletionForTest(state, offline) && SidebarHas(state, offline) &&
               HasRow(*before_completion, old_name), "stage a resource-free eject completion on an unmounted fixture letter")) return 2;
    CompletePreparedDriveEject(state, offline, false);
    check(!state.core.drive_eject && SidebarHas(state, offline) && HasRow(*before_completion, old_name),
          "an eject veto preserves the drive and visible files");
    if (!StageVolumeEjectCompletionForTest(state, offline)) return 2;
    CompletePreparedDriveEject(state, offline, true);
    check(!state.core.drive_eject && !SidebarHas(state, offline) && !HasRow(*before_completion, old_name) &&
          before_completion->current_path.empty(), "successful eject completion alone removes the drive and relocates its tab");
    log << "Failures: " << failed << std::endl;
    return failed ? 1 : 0;
}
} // namespace pulse
