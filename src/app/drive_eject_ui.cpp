#include "drive_eject_ui.h"
#include "app_internal.h"
#include "../ui/ui_renderer.h"
#include "drive_verbs.h"
#include "app_hover_preview.h"
#include "app_sidebar_refresh.h"
#include "volume_change_event.h"
#include "volume_removal_ui.h"
#include "../fs/drive_kind.h"
#include "../common/volume_path.h"
#include "../index/index_volume_release.h"
#include <future>
#include <map>
#include <thread>
#include <chrono>

namespace pulse {
struct PreparedDriveEject {
    std::wstring root;
    uint8_t type = 0;
    HWND notify = nullptr;
    app::DriveEjectPlan plan;
    app::DriveEjectRetry retry;
    DWORD error = ERROR_SUCCESS;
    bool suspended = false;
    DWORD notified_letters = 0; // UI thread; never eject a new occupant on a late completion.
    std::wstring index_pipe;
    index::VolumeReleaseLease index_release;
};
struct PendingDismount {
    std::atomic<ULONGLONG> deadline{0};
    HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~PendingDismount() { if (changed) CloseHandle(changed); }
    void SetDeadline(ULONGLONG until) {
        deadline.store(until);
        if (changed) SetEvent(changed);
    }
    void PauseIndex(const std::wstring& pipe, const std::wstring& root) {
        if (!changed || deadline.load() <= GetTickCount64()) return;
        index::VolumeReleaseLease lease;
        lease.Acquire(pipe, {root}, 3000);
        // A tray-only process may have no window timer. The worker must let
        // the service resume on its own even if the sender never follows up.
        for (;;) {
            const auto until = deadline.load(), now = GetTickCount64();
            if (until <= now || WaitForSingleObject(changed, static_cast<DWORD>(until - now)) == WAIT_FAILED) break;
        }
    }
};
struct DriveEjectTask {
    std::shared_ptr<PreparedDriveEject> prepared;
    std::map<wchar_t, std::shared_ptr<PendingDismount>> pending;
};
namespace {
DriveEjectTask& EjectState(AppState& state) {
    if (!state.core.drive_eject) state.core.drive_eject = std::make_shared<DriveEjectTask>();
    return *state.core.drive_eject;
}
void DropEmptyEjectState(AppState& state) {
    const auto& activity = state.core.drive_eject;
    if (activity && !activity->prepared && activity->pending.empty()) state.core.drive_eject.reset();
}
}
#ifdef PULSE_WITH_TEST_HOOKS
// Fixture for the completion path only: no worker, handles, device requests or leases.
bool StageVolumeEjectCompletionForTest(AppState& state, const std::wstring& root) {
    const DWORD bit = app::MountedLetterBit(root);
    const DWORD mounted = GetLogicalDrives();
    if (!state.isolatedTest || state.core.drive_eject || !mounted || !bit || (mounted & bit)) return false;
    auto task = std::make_shared<PreparedDriveEject>();
    task->root = root;
    task->plan.roots.push_back(root);
    EjectState(state).prepared = std::move(task);
    return true;
}
#endif
namespace {
void PostFailure(const std::shared_ptr<PreparedDriveEject>& task, DWORD error, app::EjectBlock block = app::EjectBlock::None) {
    auto result = std::make_unique<app::DriveVerbResult>();
    result->root = task->root;
    result->error = error;
    result->block = block;
    if (PostMessageW(task->notify, WM_DRIVE_VERB, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
}
void Append(std::vector<std::shared_future<void>>& to, std::vector<std::shared_future<void>> from) {
    to.insert(to.end(), from.begin(), from.end());
}
}

bool StartPreparedDriveEject(AppState& state, const std::wstring& root, uint8_t type,
                             const app::DriveVerbResult* previous, const ops::LockOwner* selected) {
    if (root.empty() || (state.core.drive_eject && state.core.drive_eject->prepared)) return false;
    auto task = std::make_shared<PreparedDriveEject>();
    task->root = root;
    task->type = type;
    if (previous) {
        task->retry.volume = previous->volume;
        task->retry.device = previous->device;
    }
    if (selected && selected->closable && !task->retry.volume.empty() && !task->retry.device.empty()) {
        task->retry.selected = *selected;
        task->retry.end_owner = [](const ops::LockOwner& owner) -> DWORD {
            DWORD error{};
            switch (ops::CloseLockOwner(owner, 3000, &error)) {
            case ops::CloseOwnerResult::Closed:
            case ops::CloseOwnerResult::AlreadyGone: return ERROR_SUCCESS;
            case ops::CloseOwnerResult::TimedOut: return ERROR_TIMEOUT;
            default: return error ? error : ERROR_ACCESS_DENIED;
            }
        };
    }
    task->notify = ServiceWindow(state);
    task->index_pipe = state.core.index.ReleasePipeName();
    EjectState(state).prepared = task;
    try {
        std::thread([task] {
            try {
                task->error = app::PrepareDriveEject(task->root, task->plan);
                if (!task->error && !task->retry.volume.empty() &&
                    _wcsicmp(task->retry.volume.c_str(), task->plan.volume_name.c_str()) != 0)
                    task->error = ERROR_MEDIA_CHANGED;
            }
            catch (...) { task->error = ERROR_NOT_ENOUGH_MEMORY; }
            auto payload = std::make_unique<std::shared_ptr<PreparedDriveEject>>(task);
            if (PostMessageW(task->notify, WM_DRIVE_EJECT_READY, 0, reinterpret_cast<LPARAM>(payload.get())))
                payload.release();
        }).detach();
        return true;
    } catch (...) {
        state.core.drive_eject->prepared.reset();
        DropEmptyEjectState(state);
        return false;
    }
}

namespace {
void SuspendResources(AppState& state, const std::wstring& root, std::vector<std::shared_future<void>>& releases) {
    Append(releases, state.watches.SuspendVolume(root));
    releases.push_back(state.folderSizes.SuspendVolume(root));
    auto& caches = state.core.render_caches;
    releases.push_back(caches.thumbnails.SuspendVolume(root));
    releases.push_back(caches.details.SuspendVolume(root));
    releases.push_back(caches.hover.SuspendVolume(root));
    app::ForEachWindowSharingCore(state, [&](AppState& window) {
        if (path::OnVolume(window.hoverPreview.path, root)) HideHoverPreview(window);
        Append(releases, window.renderer.SuspendVolume(root));
        Append(releases, window.quickPreview->SuspendVolume(root));
        Append(releases, window.detailsPreview.SuspendVolume(root));
        if (window.hoverArchivePreview) Append(releases, window.hoverArchivePreview->SuspendVolume(root));
        InvalidateRect(window.hwnd, nullptr, FALSE);
    });
    for (auto& pinned : state.core.pinned_previews) {
        if (pinned) Append(releases, pinned->SuspendVolume(root));
    }
}
void ResumeResources(AppState& state, const std::wstring& volume) {
    state.watches.ResumeVolume(volume);
    state.folderSizes.ResumeVolume(volume);
    auto& caches = state.core.render_caches;
    caches.thumbnails.ResumeVolume(volume);
    caches.details.ResumeVolume(volume);
    caches.hover.ResumeVolume(volume);
    app::ForEachWindowSharingCore(state, [&](AppState& window) {
        window.renderer.ResumeVolume(volume);
        window.quickPreview->ResumeVolume(volume);
        window.detailsPreview.ResumeVolume(volume);
        if (window.hoverArchivePreview) window.hoverArchivePreview->ResumeVolume(volume);
    });
    for (auto& pinned : state.core.pinned_previews) {
        if (pinned) pinned->ResumeVolume(volume);
    }
}
std::wstring LetterRoot(wchar_t letter) { return {letter, L':', L'\\'}; }
}

// VeraCrypt announces a volume-mask REMOVEPENDING, not a PnP query on the
// individual directory handles. Drop our passive reads before its lock attempt.
void HandleExternalDismount(AppState& state, DWORD letters, bool pending) {
    if (!letters || (!pending && !state.core.drive_eject)) return;
    auto& activity = EjectState(state);
    bool resumed = false;
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if (!(letters & (1u << (letter - L'A')))) continue;
        auto& holds = activity.pending;
        const auto root = LetterRoot(letter);
        if (!pending) {
            const auto found = holds.find(letter);
            if (found == holds.end()) continue;
            found->second->SetDeadline(0);
            holds.erase(found);
            if (activity.prepared && activity.prepared->suspended &&
                path::OnAnyVolume(root, activity.prepared->plan.roots)) continue;
            ResumeResources(state, root);
            resumed = true;
            continue;
        }
        auto& hold = holds[letter];
        const bool first = !hold;
        if (first) hold = std::make_shared<PendingDismount>();
        hold->SetDeadline(GetTickCount64() + 15000);
        if (!first) continue;
        std::vector<std::shared_future<void>> releases;
        SuspendResources(state, root, releases); // workers drain pending I/O; never join on the UI thread
        if (!state.isolatedTest) {
            // A test-instance must not pause the machine's index service. A
            // cancelled or expired request cannot retain a late pipe lease.
            try {
                std::thread([hold, root,
                             pipe = state.core.index.ReleasePipeName()] {
                    try { hold->PauseIndex(pipe, root); } catch (...) {}
                }).detach();
            } catch (...) {}
        }
    }
    if (resumed) SyncVisibleWatches(state);
    DropEmptyEjectState(state);
}

void ExpireExternalDismounts(AppState& state, ULONGLONG now) {
    if (!state.core.drive_eject) return;
    // A vetoed or cancelled third-party dismount need not send a failure broadcast.
    DWORD expired = 0;
    for (const auto& [letter, hold] : state.core.drive_eject->pending)
        if (now >= hold->deadline.load()) expired |= 1u << (letter - L'A');
    if (expired) HandleExternalDismount(state, expired, false);
}

void ApplyDriveEjectReady(AppState* state, LPARAM raw) {
    std::unique_ptr<std::shared_ptr<PreparedDriveEject>> payload(reinterpret_cast<std::shared_ptr<PreparedDriveEject>*>(raw));
    if (!state || !payload || !state->core.drive_eject || state->core.drive_eject->prepared != *payload) return;
    auto task = *payload;
    if (task->error != ERROR_SUCCESS) { PostFailure(task, task->error); return; }
    std::vector<std::shared_future<void>> releases;
    task->suspended = true;
    try {
        for (const auto& root : task->plan.roots) {
            SuspendResources(*state, root, releases);
        }
        std::thread([task, releases = std::move(releases)] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            try {
                for (auto& release : releases) {
                    if (!release.valid()) continue;
                    if (release.wait_until(deadline) != std::future_status::ready) {
                        PostFailure(task, ERROR_DEVICE_IN_USE, app::EjectBlock::PulseReads);
                        return;
                    }
                    release.get();
                }
            } catch (...) { PostFailure(task, ERROR_DEVICE_IN_USE, app::EjectBlock::PulseReads); return; }
            DWORD index_error = ERROR_NOT_ENOUGH_MEMORY;
            try { index_error = task->index_release.Acquire(task->index_pipe, task->plan.roots); }
            catch (...) {}
            // Older index services cannot release proactively. The actual eject still
            // verifies identity and lets the system negotiate safe device removal.
            if (index_error != ERROR_SUCCESS && index_error != ERROR_NOT_SUPPORTED) {
                PostFailure(task, index_error, app::EjectBlock::PulseIndex); return;
            }
            if (!app::StartDriveEject(task->notify, WM_DRIVE_VERB, task->root, task->type, task->plan.volume_name, task->retry))
                PostFailure(task, ERROR_NOT_ENOUGH_MEMORY);
        }).detach();
    } catch (...) { PostFailure(task, ERROR_NOT_ENOUGH_MEMORY); }
}

namespace {
template<typename Visitor>
void VisitSuspendedRoots(AppState& state, const Visitor& inherit) {
    if (!state.core.drive_eject) return;
    const auto task = state.core.drive_eject->prepared;
    if (task && task->suspended) for (const auto& root : task->plan.roots) inherit(root);
    for (const auto& entry : state.core.drive_eject->pending) inherit(LetterRoot(entry.first));
}
} // namespace

void InheritHoverArchiveSuspension(AppState& state) {
    VisitSuspendedRoots(state, [&](const std::wstring& root) { state.hoverArchivePreview->SuspendVolume(root); });
}

void InheritDriveEjectSuspension(AppState& state) {
    ExpireExternalDismounts(state, GetTickCount64());
    // Called before the new window's first layout/paint. Its private preview
    // objects have not opened files yet; shared caches are already suspended.
    VisitSuspendedRoots(state, [&](const std::wstring& root) {
        state.renderer.SuspendVolume(root);
        state.quickPreview->SuspendVolume(root);
        state.detailsPreview.SuspendVolume(root);
        if (state.hoverArchivePreview) state.hoverArchivePreview->SuspendVolume(root);
    });
}

void NoteChangedEjectLetters(AppState& state, DWORD changed_letters) {
    if (const auto& activity = state.core.drive_eject; activity && activity->prepared)
        activity->prepared->notified_letters |= changed_letters;
}

void ApplyVolumePresenceChange(AppState& state, DWORD removed_letters, DWORD arrived_letters) {
    NoteChangedEjectLetters(state, removed_letters | arrived_letters);
    app::InvalidateDriveEjectableCache();
    fs::InvalidateDriveKindCache();
    state.index.RefreshVolumesAsync();
    UpdateSidebarVolumePresence(state, removed_letters, arrived_letters);
    app::ForEachWindowSharingCore(state, [&](AppState& window) {
        if (removed_letters) HandleRemovedVolumeTabs(window, removed_letters);
        if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE);
    });
    HandleExternalDismount(state, removed_letters | arrived_letters, false);
    RefreshPath(state, L"", RefreshReason::ShellNotification);
}

void CompletePreparedDriveEject(AppState& state, const std::wstring& root, bool succeeded) {
    if (!state.core.drive_eject) return;
    auto task = state.core.drive_eject->prepared;
    if (!task || !path::EqualInsensitive(task->root, root)) return;
    if (succeeded) {
        const DWORD removed = app::UnreportedEjectLetters(root, task->plan.roots, task->notified_letters);
        if (removed) ApplyVolumePresenceChange(state, removed, 0);
    }
    task->index_release.Release();
    if (task->suspended) {
        for (const auto& volume : task->plan.roots) {
            const DWORD bit = app::MountedLetterBit(volume);
            if (!bit || !state.core.drive_eject->pending.contains(fs::DriveLetterOf(volume)))
                ResumeResources(state, volume);
        }
        SyncVisibleWatches(state);
    }
    state.core.drive_eject->prepared.reset();
    DropEmptyEjectState(state);
}
}
