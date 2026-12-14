#include "content_pack_ui.h"
#include "content_pack.h"
#include "pack_installer.h"
#include "pack_failure_ui.h"
#include "app_internal.h"
#include "../common/localization.h"
#include "../common/preview_packs.h"
#include "../common/runtime_log.h"
#include "../common/text_format.h"
#include "../index/content_search_client.h"
#include "../ui/confirm_dialog.h"
#include <algorithm>

namespace pulse {
namespace {

// pulse.exe finds a verified pack's agent through this; tests that link the
// client without the app keep finding only a sibling Pulse.Content.exe.
const bool kContentAgentLocatorRegistered =
    (index::SetContentAgentLocator(&app::LocateContentAgent), true);

using l10n::StringId;
using l10n::Get;

std::wstring Fill(std::wstring text, const std::wstring& value) {
    const size_t at = text.find(L"%s");
    if (at != std::wstring::npos) text.replace(at, 2, value);
    return text;
}

std::wstring DownloadSize() {
    return format::ByteSize(app::ContentPackDownloadBytes(app::ContentPackRelease()));
}

// One download per process, whichever window asked. Never destroyed: a
// download still running at exit just ends with the process.
app::PackInstaller& Installer() {
    static auto* installer = new app::PackInstaller;
    return *installer;
}

HWND g_owner = nullptr;       // window showing the progress, null when idle
bool g_silent = false;        // background update: no toasts
int g_progress_step = -1;     // last progress shown, in tenths
bool g_prompted = false;      // the once-per-session prompt was shown

void ShowProgress(AppState& s, int step) {
    g_progress_step = step;
    std::wstring message = Get(StringId::AiPackDownloading);
    message = Fill(message, DownloadSize());
    if (step > 0) message += L" \x00B7 " + std::to_wstring(step * 10) + L"%";
    s.notification_toast.SetKind(ui::fluent::InfoBarKind::Informational);
    s.notification_toast.Show(s.hwnd, Get(StringId::ContentPackName), std::move(message));
}

bool StartInstall(AppState& s, bool silent) {
    if (Installer().running()) return true;
    if (!Installer().Start(app::ContentPackRelease(), s.hwnd)) return false;
    g_owner = s.hwnd;
    g_silent = silent;
    g_progress_step = -1;
    diagnostics::runtime::Event("content_pack_install_started", {{"silent", static_cast<uint64_t>(silent)}});
    if (!silent) ShowProgress(s, 0);
    return true;
}

bool AskInstall(AppState& s, app::ContentPackState state) {
    ui::ConfirmDialogSpec spec;
    const std::wstring size = DownloadSize();
    spec.title = Get(StringId::ContentPackName);
    const auto message = state == app::ContentPackState::Outdated ? StringId::SearchPackUpdate :
                         state == app::ContentPackState::Damaged ? StringId::SearchPackRepair : StringId::SearchPackAsk;
    spec.message = Fill(Get(message), size);
    spec.items = {Get(StringId::SearchPackText), Get(StringId::SearchPackOcr), Get(StringId::SearchPackSemantic)};
    spec.item_glyph = L"\xE7C3";
    spec.note = Get(StringId::SearchPackNote);
    spec.confirm_text = Get(StringId::DownloadAndInstall);
    spec.cancel_text = Get(StringId::AiPackNotNow);
    spec.tone = ui::ConfirmTone::Question;
    spec.glyph = L"\xE896";  // Download
    spec.default_choice = ui::ConfirmChoice::Confirm;
    return ui::ShowConfirmDialogEx(s.hwnd, spec, s.darkMode, s.accentColor) == ui::ConfirmChoice::Confirm;
}

// After Pulse was updated: replace an installed pack quietly when the user
// lets packs update themselves. Only installed.json is read here, never the
// files, so this costs nothing at startup.
void MaybeUpdateInBackground(AppState& s) {
    const auto& release = app::ContentPackRelease();
    if (!release.file_count) return;
    const std::wstring root = packs::PacksRoot();
    if (root.empty()) return;
    std::wstring version;
    if (packs::InstalledPackDirectory(root + L"\\" + release.key, &version).empty()) return;
    if (version == release.version || !packs::LoadPackSettings().auto_update) return;
    if (app::QueryContentPackState() != app::ContentPackState::Outdated) return;  // e.g. Bundled
    StartInstall(s, true);
}

void RerunContentSearch(AppState& s) {
    if (!s.addressSearching || !s.addressSearchContent) return;
    app::Tab* tab = ActiveTab(s);
    if (!tab || !IsAddressSearchResults(tab)) return;
    // The banner of the failed search goes; the same query runs again.
    if (tab->banner_title == Get(StringId::SearchPackRequired)) {
        tab->banner_title.clear();
        tab->banner_message.clear();
    }
    tab->search_content_empty = true;  // makes the unchanged query search again
    QueueAddressSearch(s);
}

} // namespace

bool OfferContentPack(AppState& s, bool once_per_session) {
    const auto state = app::QueryContentPackState();
    if (!app::ContentPackInstallable(state)) return true;
    if (s.isolatedTest) return false;
    if (Installer().running()) {
        if (!g_silent) ShowProgress(s, std::max(g_progress_step, 0));
        return false;
    }
    if (once_per_session && g_prompted) return false;
    g_prompted = true;
    if (AskInstall(s, state) && !StartInstall(s, false)) {
        s.notification_toast.ShowError(s.hwnd, Get(StringId::ContentPackName),
                                       Get(StringId::AiPackStartFailed));
    }
    if (s.hwndAddressEdit && s.addressSearching) SetFocus(s.hwndAddressEdit);
    return false;
}

void TickContentPackInstall(AppState& s) {
    static bool checked_update = false;
    if (!checked_update && !s.isolatedTest && s.hwnd) {
        checked_update = true;
        MaybeUpdateInBackground(s);
    }
    if (!g_owner) return;
    app::PackInstaller& installer = Installer();
    if (installer.running()) {
        if (!g_silent && s.hwnd == g_owner) {
            const int step = static_cast<int>(installer.progress() * 10.0f);
            if (step != g_progress_step && step < 10) ShowProgress(s, step);
        }
        return;
    }
    // The window that asked reports the outcome, unless it was closed.
    if (s.hwnd != g_owner && IsWindow(g_owner)) return;
    DWORD error = 0;
    app::PackFailure failure = app::PackFailure::None;
    const auto outcome = installer.TakeOutcome(error, &failure);
    if (outcome == app::PackInstallOutcome::None) return;
    const bool silent = g_silent;
    g_owner = nullptr;
    diagnostics::runtime::Event("content_pack_install_done",
                                {{"outcome", static_cast<uint64_t>(outcome)}, {"error", static_cast<uint64_t>(error)},
                                 {"failure", static_cast<uint64_t>(failure)}});
    if (outcome == app::PackInstallOutcome::Installed) {
        app::ForgetVerifiedContentPack();
        if (silent) return;
        s.notification_toast.SetKind(ui::fluent::InfoBarKind::Success);
        s.notification_toast.Show(s.hwnd, Get(StringId::SearchPackInstalled),
                                  Get(StringId::ContentPackMeta), false);
        RerunContentSearch(s);
    } else if (outcome == app::PackInstallOutcome::Failed && !silent) {
        ShowPackFailure(s, FailedPack::Content, failure, error);
    }
}

bool RetryContentPackInstall(AppState& s) {
    const bool started = StartInstall(s, false);
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return started;
}

bool ContentPackBanner(DWORD error, std::wstring& title, std::wstring& message) {
    if (error != ERROR_FILE_NOT_FOUND) return false;
    if (!app::ContentPackInstallable(app::QueryContentPackState())) return false;
    title = Get(StringId::SearchPackRequired);
    message = Installer().running() ? Get(StringId::SearchPackWaiting)
                                    : Fill(Get(StringId::SearchPackEnter), DownloadSize());
    return true;
}

} // namespace pulse
