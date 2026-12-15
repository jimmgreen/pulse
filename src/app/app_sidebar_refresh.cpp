#include "drive_verbs.h"
#include "drive_eject_ui.h"
#include "app_sidebar_refresh.h"
#include "app_internal.h"
#include "app_navigation.h"
#include "sidebar_refresh_schedule.h"
#include "volume_removal_ui.h"
#include "../fs/drive_presence.h"
#include "device_registry.h"
#include "../common/localization.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

namespace pulse {
struct SidebarFolderEdit {
    HRESULT result = E_FAIL;
    std::wstring error;
    std::atomic<bool> ready{false};
    std::function<void(AppState&, HRESULT, const std::wstring&)> finish;
};

struct SidebarRefreshLoad {
    std::shared_ptr<SidebarFolderEdit> edit;
    std::atomic<bool> cancelled{false};
    std::mutex mutex;
    app::SidebarRefreshSchedule schedule;
    app::SidebarModel result;
    bool ready = false;
    bool rebuilt = false;
    bool succeeded = false;
    bool retry_rebuild = false; // UI thread only
    DWORD result_optical = 0;
    DWORD last_present = 0; // Last accepted worker observation, before filtering.
    DWORD last_optical = 0;
    bool observed = false;
};

struct SidebarKnownFolderOpen {
    app::Tab* origin = nullptr;
    uint64_t origin_generation = 0;
    int builtin = -1;
    SidebarFolderOpenMode mode = SidebarFolderOpenMode::Current;
    std::wstring path;
    std::atomic<bool> ready{false};
};

namespace {
struct ThreadErrorModeScope {
    DWORD previous = 0;
    BOOL changed = SetThreadErrorMode(SEM_FAILCRITICALERRORS, &previous);
    ~ThreadErrorModeScope() { if (changed) SetThreadErrorMode(previous, nullptr); }
};

bool SameColor(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

// The periodic refresh (every 30 s) usually finds the drives as they were;
// repainting the window for that also woke its timer and the session save.
// A system drive's usage moves by a few bytes on every pass: below 0.1%
// (under a pixel of the usage bar) it counts as unchanged.
constexpr float kUsedRatioStep = 0.001f;
DWORD ListedLetters(const std::vector<app::SidebarEntry>& drives) {
    DWORD mask = 0;
    for (const auto& drive : drives) mask |= fs::DriveLetterBit(drive.path);
    return mask;
}

void HideDriveRows(std::vector<app::SidebarEntry>& drives, DWORD mask) {
    std::erase_if(drives, [mask](const auto& row) { return (fs::DriveLetterBit(row.path) & mask) != 0; });
}

bool SameEntries(const std::vector<app::SidebarEntry>& a, const std::vector<app::SidebarEntry>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto& x = a[i];
        const auto& y = b[i];
        if (x.label != y.label || x.detail != y.detail || x.glyph != y.glyph ||
            x.fallback != y.fallback || x.icon_path != y.icon_path || x.badge != y.badge || x.badge_rgb != y.badge_rgb ||
            !SameColor(x.color, y.color) || !SameColor(x.tag_dot, y.tag_dot) ||
            x.danger != y.danger || x.is_tag != y.is_tag || x.show_count != y.show_count ||
            x.count != y.count || x.path != y.path || x.is_drive != y.is_drive ||
            x.drive_type != y.drive_type || x.drive_locked != y.drive_locked ||
            std::abs(x.used_ratio - y.used_ratio) > kUsedRatioStep || x.total_bytes != y.total_bytes ||
            x.expandable != y.expandable ||
            x.default_location != y.default_location || x.library_folders != y.library_folders ||
            x.builtin != y.builtin) {
            return false;
        }
    }
    return true;
}

struct SidebarComScope {
    HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~SidebarComScope() { if (SUCCEEDED(result)) CoUninitialize(); }
};

void StartPending(AppState& state) {
    const auto load = state.sidebarRefresh;
    const auto request = load->schedule.Begin();
    if (!request) return;
    const bool rebuild = *request || load->retry_rebuild;
    const auto recycle = state.recycle_info;
    auto drives = rebuild ? std::vector<app::SidebarEntry>{} : state.sidebar.drives;
    state.worker.EnqueueIo([load, full = rebuild, recycle, drives = std::move(drives),
                            observed = load->observed, previous = load->last_present,
                            optical = load->last_optical]() mutable {
        if (load->cancelled) return;
        app::SidebarModel result;
        bool succeeded = false;
        try {
            ThreadErrorModeScope error_mode;
            full = full || !observed || fs::DriveTopologyChanged(previous, optical);
            if (full) {
                // Known-folder Shell calls run on a pooled thread without a
                // COM apartment; capacity-only updates do not need one.
                SidebarComScope com;
                if (SUCCEEDED(com.result) || com.result == RPC_E_CHANGED_MODE) {
                    result = app::BuildSidebarModel(&recycle, &optical);
                    succeeded = true;
                }
            } else {
                result.drives = std::move(drives);
                // No cloud, network-location or device enumeration on routine
                // refreshes, but don't leave the built-in destinations frozen.
                SidebarComScope com;
                if (SUCCEEDED(com.result) || com.result == RPC_E_CHANGED_MODE)
                    result.quick_access = app::BuildBuiltinQuickAccess(&recycle);
                app::RefreshSidebarDriveCapacity(result.drives);
                succeeded = true;
            }
        } catch (...) {
            // Publish completion even on failure: WorkerPool's outer catch
            // otherwise leaves the sidebar scheduler permanently busy.
        }
        if (succeeded && full)
            for (const auto& drive : result.drives)
                if (drive.is_drive) {
                    const uint8_t type = drive.drive_type
                        ? drive.drive_type
                        : static_cast<uint8_t>(GetDriveTypeW(drive.path.c_str()));
                    app::RefreshDriveEjectable(drive.path, type);
                }
        if (load->cancelled) return;
        std::lock_guard lock(load->mutex);
        load->result = std::move(result);
        load->result_optical = optical;
        load->rebuilt = full;
        load->succeeded = succeeded;
        load->ready = true;
    });
}
} // namespace

void RequestSidebarRefresh(AppState& state, bool rebuild) {
    if (!state.sidebarRefresh) state.sidebarRefresh = std::make_shared<SidebarRefreshLoad>();
    if (state.sidebarRefresh->cancelled) return;
    state.sidebarRefresh->schedule.Request(rebuild);
    StartPending(state);
}

void RunSidebarFolderEdit(AppState& state, std::function<HRESULT(std::wstring&)> work,
                          std::function<void(AppState&, HRESULT, const std::wstring&)> finish) {
    if (!state.sidebarRefresh) state.sidebarRefresh = std::make_shared<SidebarRefreshLoad>();
    const auto load = state.sidebarRefresh;
    if (load->cancelled) return;
    if (load->edit) {
        finish(state, HRESULT_FROM_WIN32(ERROR_BUSY), {});
        return;
    }
    auto edit = std::make_shared<SidebarFolderEdit>();
    edit->finish = std::move(finish);
    load->edit = edit;
    if (!state.worker.EnqueueIo([load, edit, work = std::move(work), hwnd = state.hwnd] {
        if (load->cancelled) return;
        try {
            SidebarComScope com;
            edit->result = (SUCCEEDED(com.result) || com.result == RPC_E_CHANGED_MODE)
                ? work(edit->error) : com.result;
        } catch (...) {
            edit->result = E_FAIL;
        }
        edit->ready = true;
        if (!load->cancelled) PostMessageW(hwnd, WM_UI_KICK, 0, 0);
    })) {
        load->edit.reset();
        edit->finish(state, HRESULT_FROM_WIN32(ERROR_BUSY), {});
    }
}

void UpdateSidebarVolumePresence(AppState& state, DWORD removed_letters, DWORD arrived_letters) {
    fs::ProcessDrivePresence().Notify(removed_letters, arrived_letters);
    HideDriveRows(state.sidebar.drives, fs::RemovedDriveLetters());
    RequestSidebarRefresh(state, true);
}

bool OpenSidebarKnownFolder(AppState& state, int builtin, SidebarFolderOpenMode mode) {
    if (!app::IsBuiltinQuickAccessFolder(builtin)) return false;
    auto request = std::make_shared<SidebarKnownFolderOpen>();
    request->origin = ActiveTab(state);
    if (!request->origin) return true;
    request->origin_generation = request->origin->view_generation;
    request->builtin = builtin;
    request->mode = mode;
    state.sidebarKnownFolderOpen = request;
    if (!state.worker.EnqueueIo([request, hwnd = state.hwnd] {
        try {
            SidebarComScope com;
            if (SUCCEEDED(com.result) || com.result == RPC_E_CHANGED_MODE)
                request->path = app::ResolveBuiltinQuickAccessFolder(request->builtin);
        } catch (...) {
        }
        request->ready = true;
        PostMessageW(hwnd, WM_UI_KICK, 0, 0);
    })) state.sidebarKnownFolderOpen.reset();
    return true;
}

static void TickSidebarKnownFolderOpen(AppState& state) {
    if (!state.sidebarKnownFolderOpen || !state.sidebarKnownFolderOpen->ready) return;
    const auto request = std::exchange(state.sidebarKnownFolderOpen, {});
    const auto* tab = ActiveTab(state);
    if (!tab || tab != request->origin || tab->view_generation != request->origin_generation) return;
    if (request->path.empty()) return; // No automatic navigation to the cached old location.
    const auto entry = std::find_if(state.sidebar.quick_access.begin(), state.sidebar.quick_access.end(),
        [&](const app::SidebarEntry& row) { return row.builtin == request->builtin; });
    if (entry == state.sidebar.quick_access.end() || entry->path != request->path)
        RequestSidebarRefresh(state, true);
    switch (request->mode) {
    case SidebarFolderOpenMode::Current: NavigateTo(state, request->path); break;
    case SidebarFolderOpenMode::NewTab: OpenFolderTab(state, request->path); break;
    case SidebarFolderOpenMode::BackgroundTab: NewBackgroundTab(state, request->path); break;
    }
}

bool TickSidebarRefresh(AppState& state, ULONGLONG now) {
    TickSidebarKnownFolderOpen(state);
    const auto load = state.sidebarRefresh;
    if (!load || load->cancelled) return false;
    if (load->edit && load->edit->ready) {
        const auto edit = std::move(load->edit);
        RequestSidebarRefresh(state);
        edit->finish(state, edit->result, edit->error);
        return true;
    }
    app::SidebarModel result;
    bool ready = false;
    bool rebuilt = false;
    bool succeeded = false;
    DWORD optical = 0;
    {
        std::lock_guard lock(load->mutex);
        ready = load->ready;
        if (ready) {
            result = std::move(load->result);
            rebuilt = load->rebuilt;
            succeeded = load->succeeded;
            optical = load->result_optical;
            load->ready = false;
        }
    }
    bool applied = false;
    if (ready) {
        load->schedule.Complete(now);
        // Keep the last good model, and retry a failed rebuild on the next
        // event or normal low-frequency tick rather than looping immediately.
        if (rebuilt) load->retry_rebuild = !succeeded;
        // A newer language/volume rebuild supersedes the in-flight snapshot.
        if (succeeded && !load->schedule.RebuildPending()) {
            if (rebuilt) {
                const DWORD previous = ListedLetters(state.sidebar.drives);
                load->last_present = ListedLetters(result.drives);
                load->last_optical = optical;
                const bool had_previous = load->observed;
                load->observed = true;
                fs::ProcessDrivePresence().Reconcile(load->last_present, previous);
                HideDriveRows(result.drives, fs::RemovedDriveLetters());
                const DWORD current = ListedLetters(result.drives);
                result.system_networks = std::move(state.sidebar.system_networks);
                state.sidebar = std::move(result);
                SyncVisibleWatches(state);
                SyncDeviceSidebar(state);
                SyncSavedSearchSidebar(state);
                ApplyRecycleOccupancy(state);
                if (had_previous && previous != current) {
                    NoteChangedEjectLetters(state, previous ^ current);
                    const DWORD removed = previous & ~current;
                    if (removed) app::ForEachWindowSharingCore(state, [removed](AppState& window) {
                        HandleRemovedVolumeTabs(window, removed);
                    });
                    RefreshPath(state, L"", RefreshReason::ShellNotification);
                }
                applied = true;
            } else {
                if (!result.quick_access.empty() && !SameEntries(state.sidebar.quick_access, result.quick_access)) {
                    state.sidebar.quick_access = std::move(result.quick_access);
                    ApplyRecycleOccupancy(state);
                    applied = true;
                }
                if (!SameEntries(state.sidebar.drives, result.drives)) {
                    state.sidebar.drives = std::move(result.drives);
                    applied = true;
                }
            }
        }
    }
    load->schedule.Tick(now);
    StartPending(state);
    return applied;
}

bool SyncDeviceSidebar(AppState& state) {
    std::vector<app::SidebarEntry> rows;
    for (const auto& device : app::DeviceRegistry::Instance().Devices()) {
        app::SidebarEntry e;
        e.label = device.name;
        e.path = fs::FormatDevicePath(fs::DevicePath{device.key, L"", {}});
        e.glyph = L"\xE8EA";  // CellPhone (Segoe Fluent Icons)
        e.fallback = L"Phone";
        e.color = ui::HexColor(0x60A5FA);
        if (device.locked) {
            // Waiting for Allow / Trust on the phone.
            e.badge = l10n::Get(l10n::StringId::DeviceLockedChip);
            e.badge_rgb = 0xB7791F;
        }
        rows.push_back(std::move(e));
    }
    const auto same = [](const app::SidebarEntry& a, const app::SidebarEntry& b) {
        return a.label == b.label && a.path == b.path && a.badge == b.badge;
    };
    if (rows.size() == state.sidebar.devices.size() &&
        std::equal(rows.begin(), rows.end(), state.sidebar.devices.begin(), same))
        return false;
    state.sidebar.devices = std::move(rows);
    return true;
}

void CancelSidebarRefresh(AppState& state) {
    if (state.sidebarRefresh) state.sidebarRefresh->cancelled = true;
}
} // namespace pulse
