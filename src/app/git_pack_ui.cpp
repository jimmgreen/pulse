// Git is a version-pinned enhancement pack, separate from Git for Windows.
#include "git_pack_ui.h"
#include "git_pack.h"
#include "git_ui.h"
#include "extension_store_item_state.h"
#include "app_state.h"
#include "window_registry.h"
#include "pack_installer.h"
#include "pack_failure_ui.h"
#include "../common/localization.h"
#include "../common/preview_packs.h"
#include "../common/runtime_log.h"
#include "../common/text_format.h"
#include "../ui/confirm_dialog.h"
#include "../ui/extension_store_view.h"

namespace pulse {
namespace {
using I = l10n::StringId;
using State = app::GitPackState;

// Commands and completion run on the UI thread. Keep the owner until TakeOutcome,
// so a fast second click cannot discard a completed install before revalidation.
HWND owner = nullptr;
bool background = false;

app::PackInstaller& Installer() {
    static auto* installer = new app::PackInstaller;
    return *installer;
}

void RepaintStores(AppState& s) {
    app::ForEachWindowSharingCore(s, [](AppState& window) {
        if (window.hwnd && window.settings_store_browse) InvalidateRect(window.hwnd, nullptr, FALSE);
    });
}

bool StartInstall(AppState& s, bool silent) {
    if (!s.hwnd || s.isolatedTest || owner || !app::ContentPackInstallable(app::QueryGitPackState())) return false;
    if (!Installer().Start(app::GitPackRelease(), s.hwnd)) {
        if (!silent) ShowPackFailure(s, FailedPack::Git, app::PackFailure::Other, ERROR_INSTALL_FAILURE);
        return false;
    }
    owner = s.hwnd;
    background = silent;
    diagnostics::runtime::Event("git_pack_install_started", {{"silent", static_cast<uint64_t>(silent)}});
    RepaintStores(s);
    return true;
}

// A rollback or an older portable Pulse can see a newer installed pack.
// Only upgrade automatically when both versions are known and ordered.
bool IsUpgrade() {
    const auto target = app::GitPackRelease().version;
    int order = 0;
    return target && app::CompareStoreVersions(app::GitPackInstalledVersion(), target, order) && order < 0;
}

void OfferInstall(AppState& s) {
    const auto state = app::QueryGitPackState();
    if (!app::ContentPackInstallable(state)) return;
    const auto& release = app::GitPackRelease();
    ui::ConfirmDialogSpec spec;
    spec.title = GitPackDisplayName();
    spec.message = l10n::Get(state == State::Outdated && IsUpgrade() ? I::StoreUpdateItem :
                             state == State::Damaged ? I::StorePackRepair : I::DownloadAndInstall) +
                   L" · " + format::ByteSize(app::ContentPackDownloadBytes(release));
    std::wstring version = release.version;
    if (state == State::Outdated)
        version = app::GitPackInstalledVersion() + L" → " + version;
    spec.items = {std::wstring(release.files[0].name) + L" · " + version};
    spec.note = l10n::Get(I::GitNotFoundDetail);
    spec.confirm_text = l10n::Get(I::DownloadAndInstall);
    spec.cancel_text = l10n::Get(I::Cancel);
    spec.glyph = L"\xE896";
    spec.tone = ui::ConfirmTone::Question;
    if (ui::ShowConfirmDialogEx(s.hwnd, spec, s.darkMode, s.accentColor) == ui::ConfirmChoice::Confirm)
        StartInstall(s, false);
}

void OfferRemoval(AppState& s) {
    const auto state = app::QueryGitPackState();
    if (state != State::Ready && state != State::Outdated && state != State::Damaged) return;
    ui::ConfirmDialogSpec spec;
    spec.title = GitPackDisplayName();
    spec.message = l10n::Get(I::StoreUninstall) + L" · Pulse.Git.dll";
    spec.confirm_text = l10n::Get(I::StoreUninstall);
    spec.cancel_text = l10n::Get(I::Cancel);
    spec.tone = ui::ConfirmTone::Warning;
    spec.glyph = L"\xE74D";
    spec.default_choice = ui::ConfirmChoice::Cancel;
    if (ui::ShowConfirmDialogEx(s.hwnd, spec, s.darkMode, s.accentColor) != ui::ConfirmChoice::Confirm ||
        owner || app::QueryGitPackState() != state) return;
    DWORD error = ERROR_SUCCESS;
    const bool closed = CloseGitFeatureWindows(s);
    if (!closed) error = ERROR_BUSY;
    const bool removed = closed && app::RemoveGitPack(error);
    diagnostics::runtime::Event("git_pack_removed", {{"ok", static_cast<uint64_t>(removed)}, {"error", error}});
    if (!removed) {
        const bool busy = error == ERROR_BUSY || error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION;
        s.notification_toast.ShowError(s.hwnd, GitPackDisplayName(),
            l10n::Get(busy ? I::StoreErrorInstallBusy : error == ERROR_ACCESS_DENIED ? I::StoreErrorInstallDenied : I::OpFailed) +
            L" (" + std::to_wstring(error) + L")");
    }
    // RemoveGitPack releases the verification only after checking active users.
    if (removed || app::QueryGitPackState() != state) RefreshGitPackUi(s);
    RepaintStores(s);
}
} // namespace

std::wstring GitPackDisplayName() { return L"Git " + l10n::Get(I::GitScTitle); }

void FillGitPackView(ui::GitPackView& view) {
    using V = ui::GitPackView::State;
    switch (app::QueryGitPackState()) {
    case State::Bundled:     view.state = V::Bundled; break;
    case State::Ready:       view.state = V::Ready; break;
    case State::Missing:     view.state = V::Missing; break;
    // A different pack is only an update when newer. Otherwise offer a
    // manual compatibility repair, with both versions shown before install.
    case State::Outdated:    view.state = IsUpgrade() ? V::Outdated : V::Damaged; break;
    case State::Damaged:     view.state = V::Damaged; break;
    case State::Unavailable: view.state = V::Unavailable; break;
    }
    const auto& release = app::GitPackRelease();
    view.version = release.version ? release.version : L"";
    view.download_size = release.file_count ? format::ByteSize(app::ContentPackDownloadBytes(release)) : L"";
    view.progress = owner ? Installer().progress() : -1.0f;
}

bool GitPackAction(AppState& s, int action) {
    using V = ui::GitPackView;
    if (action == V::kCancel) {
        if (owner) Installer().Cancel();
    } else if (action == V::kInstall) {
        if (!owner && !s.isolatedTest) OfferInstall(s);
    } else if (action == V::kRemove) {
        if (!owner && !s.isolatedTest) OfferRemoval(s);
    } else return false;
    return true;
}

bool RetryGitPackInstall(AppState& s) { return StartInstall(s, false); }

void TickGitPackInstall(AppState& s) {
    static bool checked_update = false;
    if (!checked_update && !s.isolatedTest && s.hwnd) {
        checked_update = true;
        // Never opt in on behalf of the user. Only an installed older version
        // can follow Pulse updates, and only with auto-update enabled.
        if (!owner && app::QueryGitPackState() == State::Outdated && IsUpgrade() && packs::LoadPackSettings().auto_update)
            StartInstall(s, true);
    }
    if (!owner || Installer().running() || (owner != s.hwnd && IsWindow(owner))) return;
    DWORD error = ERROR_SUCCESS;
    app::PackFailure failure = app::PackFailure::None;
    auto outcome = Installer().TakeOutcome(error, &failure);
    if (outcome == app::PackInstallOutcome::None) return;
    const bool silent = background;
    owner = nullptr;
    background = false;
    if (outcome == app::PackInstallOutcome::Installed) {
        app::ForgetVerifiedGitPack();
        if (app::GitPackReady()) {
            RefreshGitPackUi(s);
            if (!silent) {
                s.notification_toast.SetKind(ui::fluent::InfoBarKind::Success);
                s.notification_toast.Show(s.hwnd, GitPackDisplayName(), l10n::Get(I::Installed), false);
            }
        } else {
            outcome = app::PackInstallOutcome::Failed;
            error = ERROR_INVALID_DATA;
            failure = app::PackFailure::Mismatch;
        }
    }
    diagnostics::runtime::Event("git_pack_install_done", {{"outcome", static_cast<uint64_t>(outcome)},
                                {"error", error}, {"failure", static_cast<uint64_t>(failure)}});
    if (outcome == app::PackInstallOutcome::Failed && !silent) ShowPackFailure(s, FailedPack::Git, failure, error);
    RepaintStores(s);
}
} // namespace pulse
