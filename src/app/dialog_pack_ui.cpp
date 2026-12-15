#include "dialog_pack_ui.h"
#include "dialog_pack.h"
#include "dialog_management_controller.h"
#include "dialog_management_ui.h"
#include "pack_installer.h"
#include "pack_failure_ui.h"
#include "app_internal.h"
#include "../common/localization.h"
#include "../common/preview_packs.h"
#include "../common/runtime_log.h"
#include "../common/text_format.h"
#include <atomic>
#include <cwchar>
#include <thread>

namespace pulse {
namespace {

using l10n::StringId;

app::PackInstaller& Installer() {
    static auto* installer = new app::PackInstaller;
    return *installer;
}

HWND g_owner = nullptr;
bool g_enable_after = false;
std::atomic<bool> g_provisioning{false};
std::atomic<bool> g_provision_done{false};
std::atomic<DWORD> g_provision_error{ERROR_SUCCESS};
// Set by the worker when the pack is not on disk yet: the download (a UI-thread
// PackInstaller) is started from TickDialogPackInstall instead.
std::atomic<bool> g_provision_needs_download{false};
// True only while the worker waits for the elevated setup run (UAC prompt).
std::atomic<bool> g_provision_elevating{false};

// Last pack state a worker computed (-1: not known yet). Verifying hashes every
// pinned file, so the UI thread only ever reads this.
std::atomic<int> g_pack_state{-1};
std::atomic<bool> g_pack_checking{false};

void StartProvisioningWorker(HWND notify) {
    if (g_provisioning.exchange(true)) return;
    g_provision_done.store(false, std::memory_order_release);
    g_provision_error.store(ERROR_SUCCESS, std::memory_order_release);
    g_provision_needs_download.store(false, std::memory_order_release);
    std::thread([notify]() {
        DWORD err = ERROR_SUCCESS;
        const auto state = app::QueryDialogPackState();
        g_pack_state.store(static_cast<int>(state), std::memory_order_release);
        if (!app::DialogPackReady(state)) {
            const bool installable = app::DialogPackInstallable(state);
            g_provision_needs_download.store(installable, std::memory_order_release);
            if (!installable) err = ERROR_FILE_NOT_FOUND;
        } else {
            g_provision_elevating.store(true, std::memory_order_release);
            if (notify && IsWindow(notify)) InvalidateRect(notify, nullptr, FALSE);
            err = app::ProvisionDialogBridgeFromVerifiedPack();
            g_provision_elevating.store(false, std::memory_order_release);
        }
        g_provision_error.store(err, std::memory_order_release);
        g_provision_done.store(true, std::memory_order_release);
        g_provisioning.store(false, std::memory_order_release);
        // TickDialogPackInstall runs from BuildVm, i.e. on paint; nothing handles a bare
        // WM_APP. Repaint the way PackInstaller does so the result lands right away.
        if (notify && IsWindow(notify)) InvalidateRect(notify, nullptr, FALSE);
    }).detach();
}

std::atomic<bool> g_removing{false};
std::atomic<bool> g_removal_done{false};
std::atomic<bool> g_removal_elevating{false};
std::atomic<DWORD> g_removal_error{ERROR_SUCCESS};

} // namespace

bool StartDialogBridgeRemoval(AppState& s) {
    if (s.isolatedTest || !s.hwnd) return false;
    if (g_removing.exchange(true)) return true;
    g_removal_done.store(false, std::memory_order_release);
    const HWND notify = s.hwnd;
    std::thread([notify]() {
        // Nothing installed (never enabled here, or already cleaned): no UAC prompt.
        DWORD err = ERROR_SUCCESS;
        if (app::DialogBridgeProvisioned()) {
            g_removal_elevating.store(true, std::memory_order_release);
            if (notify && IsWindow(notify)) InvalidateRect(notify, nullptr, FALSE);
            err = app::DisableDialogBridgeServiceElevated();
            g_removal_elevating.store(false, std::memory_order_release);
        }
        g_removal_error.store(err, std::memory_order_release);
        g_removal_done.store(true, std::memory_order_release);
        g_removing.store(false, std::memory_order_release);
        if (notify && IsWindow(notify)) InvalidateRect(notify, nullptr, FALSE);
    }).detach();
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

void RefreshDialogPackStateAsync(HWND notify) {
    if (!app::DialogPackAvailable() || g_pack_state.load(std::memory_order_acquire) >= 0) return;
    if (g_pack_checking.exchange(true)) return;
    std::thread([notify]() {
        (void)app::DialogBridgeShippedWithSetup();  // warm its cache off the UI thread
        g_pack_state.store(static_cast<int>(app::QueryDialogPackState()), std::memory_order_release);
        g_pack_checking.store(false, std::memory_order_release);
        if (notify && IsWindow(notify)) InvalidateRect(notify, nullptr, FALSE);
    }).detach();
}

bool KnownDialogPackState(app::DialogPackState& state) noexcept {
    const int value = g_pack_state.load(std::memory_order_acquire);
    if (value < 0) return false;
    state = static_cast<app::DialogPackState>(value);
    return true;
}

bool DialogPackWorking() noexcept {
    return Installer().running() || g_provisioning.load(std::memory_order_acquire) ||
           g_provision_done.load(std::memory_order_acquire) || g_removing.load(std::memory_order_acquire) ||
           g_removal_done.load(std::memory_order_acquire) || app::DialogSetupStillRunning();
}

std::wstring DialogPackStatusNote() {
    if (Installer().running()) {
        const int pct = static_cast<int>(Installer().progress() * 100.0f + 0.5f);
        std::wstring text = l10n::Get(StringId::StartupDialogsDownloading);
        const size_t at = text.find(L"{percent}");
        if (at != std::wstring::npos)
            text.replace(at, 9, std::to_wstring(pct < 0 ? 0 : (pct > 100 ? 100 : pct)) + L"%");
        return text;
    }
    // A run that outlived its wait is still installing or removing; either way it
    // is waiting on Windows, so "installing" is the honest short form.
    if (g_provision_elevating.load(std::memory_order_acquire) || app::DialogSetupStillRunning())
        return l10n::Get(StringId::StartupDialogsInstalling);
    if (g_removal_elevating.load(std::memory_order_acquire)) return l10n::Get(StringId::StartupDialogsRemoving);
    if (g_provisioning.load(std::memory_order_acquire) || g_removing.load(std::memory_order_acquire))
        return l10n::Get(StringId::StartupDialogsChecking);
    return {};
}

bool StartDialogTakeoverProvisionAndEnable(AppState& s) {
    if (s.isolatedTest || !s.hwnd) return false;
    if (DialogPackWorking()) return true;
    if (!app::DialogPackAvailable()) return false;
    // The worker decides between "provision now" and "download first": checking the
    // pack hashes every file, which must not happen on the UI thread.
    g_owner = s.hwnd;
    g_enable_after = true;
    StartProvisioningWorker(s.hwnd);
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

bool RetryDialogPackInstall(AppState& s) {
    return StartDialogTakeoverProvisionAndEnable(s);
}

void TickDialogPackInstall(AppState& s) {
    // The owner window can go away while a download or an elevated sweep is still
    // running (the user closes Settings). Nothing else ever clears g_owner /
    // g_enable_after, and DialogPackWorking() keeps returning true while
    // g_provision_done is set, which wedges the Settings button permanently.
    if (g_owner && !IsWindow(g_owner)) {
        g_owner = nullptr;
        if (!g_provisioning.load(std::memory_order_acquire)) g_enable_after = false;
    }
    if (g_owner && !Installer().running()) {
        if (s.hwnd == g_owner || !IsWindow(g_owner)) {
            DWORD error = 0;
            app::PackFailure failure = app::PackFailure::None;
            const auto outcome = Installer().TakeOutcome(error, &failure);
            if (outcome != app::PackInstallOutcome::None) {
                diagnostics::runtime::Event("dialog_pack_install_done",
                    {{"outcome", static_cast<uint64_t>(outcome)},
                     {"error", static_cast<uint64_t>(error)},
                     {"failure", static_cast<uint64_t>(failure)}});
                if (outcome == app::PackInstallOutcome::Installed) {
                    app::ForgetVerifiedDialogPack();
                    g_pack_state.store(-1, std::memory_order_release);
                    if (g_enable_after) {
                        StartProvisioningWorker(s.hwnd);
                    } else {
                        g_owner = nullptr;
                    }
                } else {
                    const bool should_report = (outcome == app::PackInstallOutcome::Failed);
                    g_owner = nullptr;
                    g_enable_after = false;
                    if (should_report) ShowPackFailure(s, FailedPack::Dialog, failure, error);
                    InvalidateRect(s.hwnd, nullptr, FALSE);
                }
            }
        }
    }

    if (g_provision_done.load(std::memory_order_acquire)) {
        // Always drain a finished sweep, even with no owner window left: the flag
        // gates DialogPackWorking(), so leaving it set disables the action forever.
        if (!g_owner || s.hwnd == g_owner || !IsWindow(g_owner)) {
            g_provision_done.store(false, std::memory_order_release);
            DWORD err = g_provision_error.load(std::memory_order_acquire);
            // The worker found no usable pack on disk: download it here (PackInstaller
            // belongs to the UI thread); the Installed outcome above resumes provisioning.
            if (g_provision_needs_download.exchange(false, std::memory_order_acq_rel)) {
                if (Installer().Start(app::DialogPackRelease(), s.hwnd)) {
                    g_owner = s.hwnd;
                    diagnostics::runtime::Event("dialog_pack_install_started", {});
                    InvalidateRect(s.hwnd, nullptr, FALSE);
                    return;
                }
                err = ERROR_NOT_READY;
            }
            const bool enable_after = g_enable_after;
            g_owner = nullptr;
            g_enable_after = false;
            diagnostics::runtime::Event("dialog_pack_provision_done", {{"error", static_cast<uint64_t>(err)}});
            OnDialogBridgeProvisionFinished(s, err, enable_after);
        }
    }

    if (g_removal_done.exchange(false, std::memory_order_acq_rel)) {
        const DWORD err = g_removal_error.load(std::memory_order_acquire);
        diagnostics::runtime::Event("dialog_bridge_removal_done", {{"error", static_cast<uint64_t>(err)}});
        OnDialogBridgeRemovalFinished(s, err);
    }
}

} // namespace pulse
