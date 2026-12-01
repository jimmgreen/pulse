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

void StartProvisioningWorker(HWND notify) {
    if (g_provisioning.exchange(true)) return;
    g_provision_done.store(false, std::memory_order_release);
    g_provision_error.store(ERROR_SUCCESS, std::memory_order_release);
    std::thread([notify]() {
        const DWORD err = app::ProvisionDialogBridgeFromVerifiedPack();
        g_provision_error.store(err, std::memory_order_release);
        g_provision_done.store(true, std::memory_order_release);
        g_provisioning.store(false, std::memory_order_release);
        if (notify && IsWindow(notify)) PostMessageW(notify, WM_APP, 0, 0);
    }).detach();
}

} // namespace

bool DialogPackWorking() noexcept {
    return Installer().running() || g_provisioning.load(std::memory_order_acquire) ||
           g_provision_done.load(std::memory_order_acquire);
}

std::wstring DialogPackStatusNote() {
    if (Installer().running()) {
        const int pct = static_cast<int>(Installer().progress() * 100.0f + 0.5f);
        wchar_t buf[64]{};
        swprintf_s(buf, L"%d%%", pct < 0 ? 0 : (pct > 100 ? 100 : pct));
        return l10n::Get(StringId::StartupDialogsChecking) + L" (" + buf + L")";
    }
    if (g_provisioning.load(std::memory_order_acquire)) {
        return l10n::Get(StringId::StartupDialogsChecking);
    }
    return {};
}

bool StartDialogTakeoverProvisionAndEnable(AppState& s) {
    if (s.isolatedTest || !s.hwnd) return false;
    if (DialogPackWorking()) return true;

    const auto state = app::QueryDialogPackState();
    if (app::DialogPackReady(state)) {
        g_owner = s.hwnd;
        g_enable_after = true;
        StartProvisioningWorker(s.hwnd);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return true;
    }
    if (!app::DialogPackInstallable(state)) return false;
    if (!Installer().Start(app::DialogPackRelease(), s.hwnd)) return false;
    g_owner = s.hwnd;
    g_enable_after = true;
    diagnostics::runtime::Event("dialog_pack_install_started", {});
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

bool RetryDialogPackInstall(AppState& s) {
    return StartDialogTakeoverProvisionAndEnable(s);
}

void TickDialogPackInstall(AppState& s) {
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
        if (!g_owner || s.hwnd == g_owner || !IsWindow(g_owner)) {
            g_provision_done.store(false, std::memory_order_release);
            const DWORD err = g_provision_error.load(std::memory_order_acquire);
            const bool enable_after = g_enable_after;
            g_owner = nullptr;
            g_enable_after = false;
            diagnostics::runtime::Event("dialog_pack_provision_done", {{"error", static_cast<uint64_t>(err)}});
            OnDialogBridgeProvisionFinished(s, err, enable_after);
        }
    }
}

} // namespace pulse
