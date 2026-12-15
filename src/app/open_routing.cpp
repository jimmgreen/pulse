// open_routing.cpp - Folders from outside Pulse, plan §6 (see open_routing.h).
#include "open_routing.h"
#include "location_foreground.h"

#include "app_internal.h"
#include "app_commands.h"
#include "extension_store_ui.h"
#include "extensions/native/command_contributions.h"
#include "extensions/native/associations_adapter_host.h"
#include "extensions/ext_open_intent.h"
#include "../ops/archive_open_fallback.h"
#include "../../extensions/7zip/takeover_record.h"
#include "../common/localization.h"
#include "../common/path_utils.h"
#include "../common/reveal_item_entry.h"
#include "../common/picker_pulse_open.h"
#include "app_messages.h"
#include "closed_windows.h"
#include "default_file_manager.h"
#include "external_open.h"
#include "search_tab_handoff.h"
#include "tray_reveal.h"
#include "window_factory.h"
#include "window_merge.h"
#include "window_registry.h"
#include "../common/runtime_log.h"

#include <algorithm>
#include <map>
#include <optional>
#include <vector>

namespace pulse {
namespace {

// Interrupting this window would cost the user something: a rename or an
// address being typed, a dialog it owns, or mouse capture anywhere on the UI
// thread (every Pulse window shares it): a tab, splitter or file drag (OLE
// captures too), an open menu, the move loop of a dragged-out tab.
bool IsBusy(const AppState& s) {
    if (s.renameIndex >= 0 || s.addressEditing) return true;
    if (s.hwnd && !IsWindowEnabled(s.hwnd)) return true;
    return GetCapture() != nullptr;
}

bool ConfirmExternalWindowReveal(const AppState& target) {
    const auto state = app::InspectWindowRevealState(target.hwnd);
    if (state.Restored()) return true;
    diagnostics::runtime::Event("external_reveal_failed", {
        {"window", reinterpret_cast<uintptr_t>(target.hwnd)}, {"window_valid", state.valid},
        {"visible_after", state.visible}, {"minimized_after", state.minimized},
        {"foreground_after", state.foreground}}, diagnostics::runtime::Level::Warning);
    return false;
}

int LayoutTabIndex(const AppState& s, const void* tab) {
    if (!tab) return -1;
    for (size_t i = 0; i < s.window_tabs.items.size(); ++i)
        if (s.window_tabs.items[i].get() == tab) return static_cast<int>(i);
    return -1;
}

const void* ActiveLayoutTab(const AppState& s) {
    return s.window_tabs.active < s.window_tabs.items.size() ? s.window_tabs.items[s.window_tabs.active].get()
                                                             : nullptr;
}

app::ExternalOpenPolicy OpenPolicy(const AppState& s) {
    const int value = s.appPrefs.external_open;
    return value >= 0 && value <= 3 ? static_cast<app::ExternalOpenPolicy>(value) : app::ExternalOpenPolicy::Smart;
}

// Rule 7: says where the folder went and offers the other way (one click,
// WM_CONVERT_EXTERNAL_OPEN). A capsule in the window that shows it (M7i).
void ShowOpenToast(AppState& s, app::OpenConversion offer) {
    const app::LayoutTab* active = s.window_tabs.Active();
    const bool to_tab = offer == app::OpenConversion::ToTab;
    s.notification_toast.ShowSnack(
        s.hwnd, to_tab ? ui::SnackIcon::Window : ui::SnackIcon::Tab,
        l10n::Get(to_tab ? l10n::StringId::OpenedInNewWindow : l10n::StringId::OpenedInTab),
        active ? app::LayoutTabTitle(*active) : std::wstring(),
        {{l10n::Get(to_tab ? l10n::StringId::SnackToTab : l10n::StringId::SnackToWindow), WM_CONVERT_EXTERNAL_OPEN}});
}

void ForgetOpenToast(AppCore& core) {
    core.open_convert = app::OpenConversion::None;
    core.open_convert_window = nullptr;
    core.open_convert_tab = nullptr;
    core.open_convert_into = nullptr;
}

// File Explorer opened an archive whose file type 接管压缩包 made Pulse's (extensions/7zip):
// "pulse:extract:<path>" or "pulse:archive-preview:<path>". The path comes after the prefix.
struct ArchiveLaunch { std::wstring path; bool extract = true; };
std::optional<ArchiveLaunch> ParseArchiveLaunch(const std::wstring& raw) {
    for (const auto& [prefix, extract] : {std::pair<std::wstring_view, bool>{takeover::kExtractLaunch, true},
                                          {takeover::kPreviewLaunch, false}}) {
        if (raw.size() <= prefix.size() || CompareStringOrdinal(raw.data(), static_cast<int>(prefix.size()), prefix.data(),
                                                                static_cast<int>(prefix.size()), TRUE) != CSTR_EQUAL) continue;
        ArchiveLaunch launch{raw.substr(prefix.size()), extract};
        while (!launch.path.empty() && launch.path.front() == L'"') launch.path.erase(launch.path.begin());
        while (!launch.path.empty() && launch.path.back() == L'"') launch.path.pop_back();
        return launch;
    }
    return std::nullopt;
}

// 在 Pulse 里打开: the quick preview opens on the archive's row, once its folder has loaded and
// selected it (a preview shown earlier follows the selection away). Gives up after about 10 s.
struct PendingPreview { std::wstring path; int ticks = 0; };
constexpr UINT_PTR kArchivePreviewTimer = 0x50A7C;
std::map<HWND, PendingPreview>& PendingPreviews() {
    static std::map<HWND, PendingPreview> pending;
    return pending;
}
bool SamePath(std::wstring_view a, std::wstring_view b) {
    const auto lhs = path::StripExtendedPathPrefix(a);
    const auto rhs = path::StripExtendedPathPrefix(b);
    return CompareStringOrdinal(lhs.c_str(), -1, rhs.c_str(), -1, TRUE) == CSTR_EQUAL;
}
void CALLBACK PreviewTick(HWND hwnd, UINT, UINT_PTR id, DWORD) {
    auto& pending = PendingPreviews();
    const auto at = pending.find(hwnd);
    AppState* s = GetAppState(hwnd);
    ui::QuickPreviewItem item;
    const bool ready = at != pending.end() && s && SelectedQuickPreviewItem(*s, item) && SamePath(item.path, at->second.path);
    if (!ready && at != pending.end() && s && ++at->second.ticks < 50) return;
    KillTimer(hwnd, id);
    if (at != pending.end()) pending.erase(at);
    if (ready) OpenQuickPreview(*s, item, true);
}
}  // namespace

void PreviewArchiveWhenSelected(AppState& target, const std::wstring& path) {
    ui::QuickPreviewItem item;
    if (SelectedQuickPreviewItem(target, item) && SamePath(item.path, path)) {
        KillTimer(target.hwnd, kArchivePreviewTimer);
        PendingPreviews().erase(target.hwnd);
        OpenQuickPreview(target, item, true);
        return;
    }
    PendingPreviews()[target.hwnd] = {path, 0};
    SetTimer(target.hwnd, kArchivePreviewTimer, 200, PreviewTick);
}

bool ExternalOpenWindowBusy(const AppState& state) { return IsBusy(state); }

bool IsArchiveLaunch(const std::wstring& raw) { return ParseArchiveLaunch(raw).has_value(); }

bool IsExtensionOpenLaunch(const std::wstring& raw) { return extensions::IsExtOpenIntent(raw); }

ExternalOpenResult OpenExternalFolder(AppState& mru, const std::wstring& intent, bool reveal) {
    std::wstring item;
    const auto picker = picker_pulse_open::Parse(intent);
    if ((intent.starts_with(picker_pulse_open::kFolder) || intent.starts_with(picker_pulse_open::kFile)) && !picker)
        return {ExternalOpenStatus::Failed, nullptr};
    if (picker) { item = picker->path; reveal = picker->file; }
    if (intent.starts_with(reveal_item_entry::kIntent)) {
        const auto target = std::wstring_view(intent).substr(reveal_item_entry::kIntent.size());
        if (!reveal_item_entry::ValidTarget(target)) return {ExternalOpenStatus::Failed, nullptr};
        item.assign(target);
        reveal = true;
    }
    const auto& raw = item.empty() ? intent : item;
    // The archive is shown selected in its folder (as any file Pulse is asked to open), then extracted
    // there or previewed. Nothing runs until a window has taken it, so a deferred request is retried whole.
    if (const auto archive = ParseArchiveLaunch(raw)) {
        const DWORD attributes = GetFileAttributesW(archive->path.c_str());
        const bool file = attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
        const auto result = OpenExternalFolder(mru, archive->path, false);
        if (!file || result.status != ExternalOpenStatus::Dispatched || !result.target) return result;
        AppState& target = *result.target;
        if (archive->extract) {
            if (!extensions::native::HandleArchiveOpenFallback(target, archive->path)) {
                // The 7-Zip extension is gone or turned off: give the archive types back, then open it as Windows would.
                takeover::RemoveAll();
                target.ops.OpenWith(archive->path, false);
            }
        } else {
            PreviewArchiveWhenSelected(target, archive->path);
        }
        return result;
    }
    if (const auto ext_open = extensions::ParseExtOpenIntent(raw)) {
        const DWORD attributes = GetFileAttributesW(ext_open->path.c_str());
        const bool file = attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
        const auto result = OpenExternalFolder(mru, ext_open->path, false);
        if (!file || result.status != ExternalOpenStatus::Dispatched || !result.target) return result;
        AppState& target = *result.target;
        if (!extensions::native::HandleExtensionFileOpen(
                target, ext_open->package_id, ext_open->handler_id, ext_open->path, ext_open->preview)) {
            extensions::native::RemovePackageAssociationsOnHost(ext_open->package_id);
            target.ops.OpenWith(ext_open->path, false);
        }
        return result;
    }
    // 只呼出 (external_open = 3): a launch without a folder — Win+E, the taskbar
    // icon, an explicit "raise" — only raises the window instead of opening a
    // new window or tab. Requests that carry a folder keep their behaviour.
    const bool bare_launch = raw.empty() || raw == L"pulse:win-e" || raw == L"pulse:activate";
    const bool activate = raw == L"pulse:activate" ||
        (bare_launch && OpenPolicy(mru) == app::ExternalOpenPolicy::AlwaysActivate);
    const bool icon = raw.empty();
    const bool win_e = raw == L"pulse:win-e";
    const bool explicit_window = raw == L"pulse:new-window" || raw == L"pulse:this-pc";
    const bool explicit_tab = raw == L"pulse:new-tab";
    const bool launch = activate || icon || win_e || explicit_window || explicit_tab || app::IsThisPcArgument(raw);
    if (!launch && !reveal && !mru.shot.active && IsExtensionPackageFilePath(raw)) {
        std::wstring unquoted = raw;
        while (!unquoted.empty() && unquoted.front() == L'"') unquoted.erase(unquoted.begin());
        while (!unquoted.empty() && unquoted.back() == L'"') unquoted.pop_back();
        const wchar_t root_buf[4] = {
            unquoted.size() >= 3 ? unquoted[0] : L'\0', L':', L'\\', L'\0'};
        const UINT drive_type = (!fs::IsUncPath(unquoted) && unquoted.size() >= 3 &&
                                 unquoted[1] == L':' && (unquoted[2] == L'\\' || unquoted[2] == L'/'))
            ? GetDriveTypeW(root_buf)
            : DRIVE_UNKNOWN;
        const bool local_drive = (drive_type == DRIVE_FIXED || drive_type == DRIVE_REMOVABLE ||
                                  drive_type == DRIVE_RAMDISK);
        const DWORD attrs = local_drive ? GetFileAttributesW(unquoted.c_str()) : FILE_ATTRIBUTE_NORMAL;
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            std::vector<AppState*> pkg_windows;
            std::vector<app::ExternalOpenWindow> pkg_snapshot;
            app::ForEachWindowSharingCore(mru, [&](AppState& w) {
                if (!w.hwnd) return;
                app::ExternalOpenWindow e;
                e.minimized = IsIconic(w.hwnd) != FALSE;
                e.hidden = !IsWindowVisible(w.hwnd);
                e.busy = IsBusy(w);
                e.last_input_tick = w.last_input_tick;
                pkg_windows.push_back(&w);
                pkg_snapshot.push_back(e);
            });
            if (pkg_windows.empty()) return {ExternalOpenStatus::Failed, nullptr};
            const auto pkg_decision = app::DecideLaunchTarget(2, pkg_snapshot, false);
            if (pkg_decision.action == app::ExternalOpenAction::Deferred) {
                return {ExternalOpenStatus::Deferred, nullptr};
            }
            AppState* pkg_target = pkg_decision.window < pkg_windows.size() ? pkg_windows[pkg_decision.window] : pkg_windows.front();
            RevealWindow(*pkg_target);
            if (!ConfirmExternalWindowReveal(*pkg_target)) return {ExternalOpenStatus::Failed, nullptr};
            OpenExtensionPackageInStore(*pkg_target, unquoted);
            return {ExternalOpenStatus::Dispatched, pkg_target};
        }
    }
    const bool this_pc = launch;
    const auto* current = ActiveTab(mru);
    const std::wstring path = icon || win_e || raw == L"pulse:new-window" || explicit_tab
        ? (mru.appPrefs.new_window_shows == 0 ? mru.appPrefs.home_folder :
           mru.appPrefs.new_window_shows == 1 ? std::wstring() :
           current ? app::AddressSearchHandoffPath(*current) : std::wstring())
        : this_pc ? std::wstring() : ResolveOpenFolderPath(raw, reveal);
    if (!item.empty() && path.empty()) return {ExternalOpenStatus::Failed, nullptr};
    // Screenshot runs stay one window (plan §8.7); nothing to open stays as before.
    if (mru.shot.active || (!this_pc && path.empty())) {
        OpenFolderInNewTab(mru, raw, reveal);
        if (!mru.shot.active && !ConfirmExternalWindowReveal(mru)) return {ExternalOpenStatus::Failed, nullptr};
        return {ExternalOpenStatus::Dispatched, &mru};
    }
    AppCore& core = mru.core;
    const uint64_t now = GetTickCount64();
    // Read before any Pulse window comes forward: where the request came from.
    const auto origin = app::CaptureLocationActivation();
    const HWND foreground = origin.previous;

    std::vector<AppState*> windows;
    std::vector<app::ExternalOpenWindow> snapshot;
    app::ExternalOpenBatch batch = core.open_batch;
    bool batch_tab_movable = false;
    app::ForEachWindowSharingCore(mru, [&](AppState& w) {
        if (!w.hwnd) return;
        app::ExternalOpenWindow e;
        e.shows_folder = !this_pc && ShowsFolder(w, path);
        e.minimized = IsIconic(w.hwnd) != FALSE;
        e.hidden = !IsWindowVisible(w.hwnd);
        e.busy = IsBusy(w);
        e.last_input_tick = w.last_input_tick;
        e.batch_window = core.open_batch_window && w.hwnd == core.open_batch_window;
        if (e.batch_window)
            batch_tab_movable = LayoutTabIndex(w, core.open_batch_tab) >= 0 && w.window_tabs.items.size() >= 2;
        windows.push_back(&w);
        snapshot.push_back(e);
    });
    if (windows.empty()) return {ExternalOpenStatus::Failed, nullptr};
    // The first tab can only move out while it is still there and not alone.
    batch.tab_movable = batch.tab_movable && batch_tab_movable;

    const app::ExternalOpenPolicy policy = picker ? app::ExternalOpenPolicy::AlwaysTab : OpenPolicy(mru);
    app::ExternalOpenRequest request;
    request.new_window = false;
    request.can_dedupe = !this_pc && !picker;
    request.tick = now;
    const int launch_mode = activate ? 2 : explicit_tab ? 1 : icon ? mru.appPrefs.open_pulse_icon :
        win_e ? mru.appPrefs.open_win_e : mru.appPrefs.open_this_pc;
    const app::ExternalOpenDecision decision = activate ? app::DecideActivationTarget(snapshot) : launch
        ? app::DecideLaunchTarget(launch_mode, snapshot, explicit_window)
        : app::DecideOpenTarget(request, snapshot, batch, policy);

    const uint64_t launch_entry = activate ? 1u : icon ? 2u : win_e ? 3u : explicit_window ? 4u : explicit_tab ? 5u : 6u;
    const auto log_launch = [&](const char* event, uint64_t status) {
        if (launch) diagnostics::runtime::Event(event, {{"entry", launch_entry},
            {"mode", static_cast<uint64_t>(launch_mode)}, {"action", static_cast<uint64_t>(decision.action)},
            {"windows_before", snapshot.size()}, {"windows_after", core.windows.Count()}, {"status", status}});
    };
    log_launch("external_launch_decision", 0);
    AppState* target = nullptr;
    bool opened = false;
    HWND into = nullptr;  // where "make it a tab" sends the tabs back
    const auto open_window = [&](AppState& from, AppState* adopt_from, size_t adopt_index) -> AppState* {
        WindowInit init;
        init.path = path;
        init.adopt_from = adopt_from;
        init.adopt_index = adopt_index;
        POINT cursor{};
        init.monitor = launch && GetCursorPos(&cursor) ? MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST) :
            foreground ? MonitorFromWindow(foreground, MONITOR_DEFAULTTONULL) : nullptr;
        const HWND hwnd = OpenPulseWindow(from, init);
        return hwnd ? core.windows.Lookup(hwnd) : nullptr;
    };
    switch (decision.action) {
    case app::ExternalOpenAction::Deferred:
        log_launch("external_launch_result", static_cast<uint64_t>(ExternalOpenStatus::Deferred));
        return {ExternalOpenStatus::Deferred, nullptr};
    case app::ExternalOpenAction::Activate:
    case app::ExternalOpenAction::Tab:
    case app::ExternalOpenAction::JoinBatch:
        // OpenFolderInNewTab restores a minimized or hidden window (a fresh
        // start from the tray included) and brings an open folder forward.
        target = windows[decision.window];
        if (launch) {
            if (decision.action != app::ExternalOpenAction::Activate) OpenTabAt(*target, path);
            // Taskbar activation preserves the existing tabs even when normal
            // close-to-tray reopening is configured to start at a fresh location.
            if (activate) target->hidden_to_tray = false;
            RevealWindow(*target);
        } else if (picker) {
            OpenTabAt(*target, path);
            if (picker->file) SelectLaunchedFile(*target, raw, true);
            RevealWindow(*target);
        } else OpenFolderInNewTab(*target, raw, reveal);
        opened = decision.action != app::ExternalOpenAction::Activate;
        break;
    case app::ExternalOpenAction::NewWindow:
        if ((target = open_window(mru, nullptr, 0)) != nullptr) {
            opened = true;
            into = windows.front()->hwnd;
            if (!this_pc) SelectLaunchedFile(*target, raw, reveal);
            RevealWindow(*target);
        }
        break;
    case app::ExternalOpenAction::PromoteBatch: {
        AppState& from = *windows[decision.window];
        const int index = LayoutTabIndex(from, core.open_batch_tab);
        // The new window takes the batch's first tab alive (as Ctrl+Shift+M
        // does), then this folder opens next to it.
        if (index >= 0 && (target = open_window(from, &from, static_cast<size_t>(index))) != nullptr) {
            opened = true;
            into = from.hwnd;
            OpenFolderInNewTab(*target, raw, reveal);
        }
        break;
    }
    }
    if (target && !launch) app::FinishLocationActivation(target->hwnd, origin);
    if (!target || !ConfirmExternalWindowReveal(*target)) {
        log_launch("external_launch_result", static_cast<uint64_t>(ExternalOpenStatus::Failed));
        return {ExternalOpenStatus::Failed, nullptr};
    }

    if (launch) {
        log_launch("external_launch_result", static_cast<uint64_t>(ExternalOpenStatus::Dispatched));
        if (opened && decision.reason == app::ExternalOpenReason::Busy)
            target->notification_toast.ShowSnack(target->hwnd, ui::SnackIcon::Window,
                l10n::Get(l10n::StringId::OpenBusyNewWindow), L"", {});
        return {ExternalOpenStatus::Dispatched, target};
    }

    const bool tab_movable = decision.action == app::ExternalOpenAction::Tab && target->window_tabs.items.size() >= 2;
    // Whether the folder sits in a window opened for it or for its batch.
    const bool in_new_window = decision.action == app::ExternalOpenAction::NewWindow ||
                               decision.action == app::ExternalOpenAction::PromoteBatch ||
                               (decision.action == app::ExternalOpenAction::JoinBatch && batch.window_is_new);
    if (decision.action == app::ExternalOpenAction::JoinBatch && target->hwnd == core.open_convert_window)
        into = core.open_convert_into;  // the batch's toast already knew where it came from
    core.open_batch = app::NextOpenBatch(batch, request, decision, opened, tab_movable);
    if (opened) {
        core.open_batch_window = target->hwnd;
        core.open_batch_tab = decision.action == app::ExternalOpenAction::Tab ? ActiveLayoutTab(*target) : nullptr;
    } else if (core.open_batch.count == 0) {
        core.open_batch_window = nullptr;
        core.open_batch_tab = nullptr;
    }
    const app::OpenConversion offer =
        opened ? app::OfferedConversion(decision, policy, in_new_window, target->window_tabs.items.size() >= 2)
               : app::OpenConversion::None;
    // "Make it a tab" needs a window to go back to.
    if (offer == app::OpenConversion::None || (offer == app::OpenConversion::ToTab && !into)) {
        if (opened) ForgetOpenToast(core);
        return {ExternalOpenStatus::Dispatched, target};
    }
    core.open_convert = offer;
    core.open_convert_window = target->hwnd;
    core.open_convert_tab = ActiveLayoutTab(*target);
    core.open_convert_into = into;
    ShowOpenToast(*target, offer);
    return {ExternalOpenStatus::Dispatched, target};
}

void ConvertExternalOpen(AppState& s) {
    AppCore& core = s.core;
    const app::OpenConversion offer = core.open_convert;
    if (offer == app::OpenConversion::None || core.open_convert_window != s.hwnd) return;  // an older toast
    const void* const tab = core.open_convert_tab;
    const HWND into_hwnd = core.open_convert_into;
    ForgetOpenToast(core);
    core.open_batch = {};  // its window or its tab is about to change
    core.open_batch_window = nullptr;
    core.open_batch_tab = nullptr;

    AppState* shown = nullptr;
    if (offer == app::OpenConversion::ToTab) {
        // Every tab of the window opened for the folder (its batch, or tabs
        // added since) goes back after the active tab of the window it would
        // otherwise have opened in; this window closes.
        AppState* into = into_hwnd && into_hwnd != s.hwnd ? core.windows.Lookup(into_hwnd) : nullptr;
        if (!into) into = core.windows.MostRecentExcept(s.hwnd);
        if (!into || s.window_tabs.items.empty()) return;
        const size_t insert_at = into->window_tabs.active + 1;
        const HWND hwnd = s.hwnd;
        ShowWindow(hwnd, SW_HIDE);  // it must not paint while its tabs leave
        (void)MergeTabsInto(s, *into, (std::min)(insert_at, into->window_tabs.items.size()));
        if (!s.window_tabs.items.empty()) {
            ShowWindow(hwnd, SW_SHOWNORMAL);
            return;
        }
        DestroyWindow(hwnd);  // `s` is gone from here on
        shown = into;
        RevealWindow(*shown);
    } else {
        const int index = LayoutTabIndex(s, tab);
        if (index < 0 || s.window_tabs.items.size() < 2) return;
        WindowInit init;
        if (const app::Tab* view = s.window_tabs.items[static_cast<size_t>(index)]->ActiveFolder())
            init.path = view->current_path;
        init.adopt_from = &s;
        init.adopt_index = static_cast<size_t>(index);
        const HWND hwnd = OpenPulseWindow(s, init);
        if (!hwnd || !(shown = core.windows.Lookup(hwnd))) return;
        SetForegroundWindow(hwnd);
    }
    // Rule 7: the same way 3 times in a row -> ask once whether that should
    // be the default (WM_ADOPT_OPEN_POLICY). Never changed unasked.
    if (!app::NoteOpenConversion(core.open_convert_streak, offer)) return;
    core.open_suggested = app::SuggestedOpenPolicy(offer);
    shown->notification_toast.ShowSnack(
        shown->hwnd, ui::SnackIcon::Suggest,
        l10n::Get(offer == app::OpenConversion::ToTab ? l10n::StringId::OpenSuggestTab : l10n::StringId::OpenSuggestWindow),
        l10n::Get(l10n::StringId::SnackStreak),
        {{l10n::Get(l10n::StringId::SnackSetDefault), WM_ADOPT_OPEN_POLICY}, {l10n::Get(l10n::StringId::SnackNotNow), 0}},
        {}, 9000);
}

void AdoptSuggestedOpenPolicy(AppState& s) {
    const app::ExternalOpenPolicy policy = s.core.open_suggested;
    if (policy == app::ExternalOpenPolicy::Smart) return;
    s.core.open_suggested = app::ExternalOpenPolicy::Smart;
    s.settings.ExternalOpen(static_cast<int>(policy));  // saves, as the settings page does
    app::ForEachWindowSharingCore(s, [](AppState& w) { InvalidateRect(w.hwnd, nullptr, FALSE); });
}

void NoteUserInput(AppState& any, const MSG& msg) {
    switch (msg.message) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
    case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK: case WM_XBUTTONDBLCLK:
    case WM_NCLBUTTONDOWN: case WM_NCRBUTTONDOWN:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        break;
    default:
        return;
    }
    if (!msg.hwnd) return;
    if (AppState* w = any.core.windows.Lookup(GetAncestor(msg.hwnd, GA_ROOT))) {
        const uint64_t now = GetTickCount64();
        w->previous_use_tick = app::PreviousUseTick(w->previous_use_tick, w->last_input_tick, now);
        w->last_input_tick = now;
        if (auto* layout = w->window_tabs.Active(); layout && layout->explorer_transaction)
            layout->explorer_transaction->user_interacted = true;
    }
}

}  // namespace pulse
