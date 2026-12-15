// shell_window_sync.cpp — see shell_window_sync.h.
#include "shell_window_sync.h"
#include "shell_integration_policy.h"
#include "location_foreground.h"
#include "../common/shell_open_entry.h"
#include "../common/display_path.h"
#include "../common/localization.h"
#include "direct_reveal_bootstrap.h"
#include "../common/runtime_log.h"
#include "explorer_takeover_probe.h"
#include "explorer_takeover_targets.h"
#include <unordered_set>

#include "app_input.h"
#include "app_navigation.h"
#include "app_runtime.h"
#include "app_state.h"
#include "open_routing.h"
#include "tray_reveal.h"
#include "window_registry.h"
#include "../common/path_utils.h"
#include "../ui/ui_view_model.h"

#include <shlobj.h>
#include <algorithm>

namespace pulse {
namespace {

// Shot and test runs stay out of the real shell. Selftest builds can opt an
// isolated instance in (`variable` set) for real-shell tests; it never
// touches the user's Pulse, but it does take part in the shell.
bool ShellIntegrationAllowed(const AppState& s, const wchar_t* variable) {
    if (s.shot.active || s.menushot) return false;
    if (!s.isolatedTest) return true;
#ifdef PULSE_WITH_SELFTEST
    return GetEnvironmentVariableW(variable, nullptr, 0) > 0;
#else
    (void)variable;
    return false;
#endif
}

bool ShellWindowsEnabled(const AppState& s) {
    if (s.isolatedTest) return ShellIntegrationAllowed(s, L"PULSE_TEST_SHELL_WINDOWS");
    return ShellIntegrationAllowed(s, nullptr) && app::ShellPolicyFor(s.appPrefs).direct_folders;
}

app::ExplorerTakeoverTargets ExplorerTargets(const AppState& s) {
    if (s.isolatedTest) {
        const bool enabled = ExplorerTakeoverProbeRequested(s) ? ExplorerTakeoverProbeScope(s) != nullptr :
            ShellIntegrationAllowed(s, L"PULSE_TEST_EXPLORER_TAKEOVER");
        return {enabled, enabled, enabled};
    }
    if (!ShellIntegrationAllowed(s, nullptr)) return {};
    const auto policy = app::ShellPolicyFor(s.appPrefs);
    return {policy.observe_folders, policy.this_pc, policy.recycle_bin};
}

} // namespace

void SyncExplorerTakeover(AppState& s) {
    s.single_instance.SetRevealEnabled(ShellWindowsEnabled(s) && !s.core.exiting);
    app::ConfigureDirectRevealBootstrap(false);
    const bool win_e_enabled = ShellIntegrationAllowed(s, L"PULSE_TEST_WIN_E_HOTKEY") &&
        app::ShellPolicyFor(s.appPrefs).win_e &&
        s.single_instance.OwnsEndpoint(ServiceWindow(s)) && !s.core.exiting;
    if (win_e_enabled && !s.core.win_e_hotkey)
        s.core.win_e_hotkey = std::make_unique<app::WinEHotkey>(s.single_instance, ServiceWindow(s), WM_OPEN_EXTERNAL);
    else if (!win_e_enabled && s.core.win_e_hotkey) s.core.win_e_hotkey.reset();
    app::HandoffDiagnostics::sink.store(+[](uint64_t id, app::HandoffPhase phase, uint64_t code,
                                          uint64_t detail, uint64_t elapsed) noexcept {
        diagnostics::runtime::Event("explorer_handoff", {{"request_id", id},
            {"phase", static_cast<uint64_t>(phase)}, {"code", code}, {"detail", detail}, {"elapsed_ms", elapsed}},
            phase == app::HandoffPhase::CloseFailed ? diagnostics::runtime::Level::Error : diagnostics::runtime::Level::Info);
    }, std::memory_order_release);
    const auto targets = ExplorerTargets(s);
    const bool enabled = targets.Any();
    const uint64_t config = uint64_t(enabled) | (uint64_t(s.appPrefs.integration_enabled) << 1) |
        (uint64_t(s.appPrefs.take_over_explorer_windows) << 2) |
        (uint64_t(s.appPrefs.integration_this_pc) << 4) | (uint64_t(s.isolatedTest) << 5) |
        (uint64_t(s.appPrefs.integration_folders) << 6) | (uint64_t(s.appPrefs.open_folders_in_pulse) << 7) |
        (uint64_t(s.appPrefs.integration_recycle_bin) << 8) | (uint64_t(s.appPrefs.take_over_this_pc) << 9) |
        (uint64_t(s.appPrefs.take_over_recycle_bin) << 10);
    static uint64_t last_config = UINT64_MAX;
    const bool config_changed = last_config != config;
    last_config = config;
    if (config_changed)
        diagnostics::runtime::Event("explorer_takeover_config", {{"enabled", enabled},
            {"integration", s.appPrefs.integration_enabled}, {"takeover", s.appPrefs.take_over_explorer_windows},
            {"this_pc", s.appPrefs.integration_this_pc},
            {"recycle_bin", s.appPrefs.integration_recycle_bin}, {"isolated", s.isolatedTest}, {"folders_requested", s.appPrefs.integration_folders},
            {"folders_direct_desired", app::ShellPolicyFor(s.appPrefs).folders},
            {"folders_direct_active", s.appPrefs.open_folders_in_pulse},
            {"this_pc_active", s.appPrefs.take_over_this_pc}, {"recycle_bin_active", s.appPrefs.take_over_recycle_bin}});
    if (enabled && !s.explorer_takeover) {
        // Requests reach the most recent window through the host.
        s.explorer_takeover = std::make_unique<app::ExplorerWindowTakeover>(s.single_instance.CreateExplorerSubmissionPort(ServiceWindow(s), WM_OPEN_EXTERNAL), ExplorerTakeoverProbeScope(s), targets);
    } else if (!enabled && s.explorer_takeover) {
        s.explorer_takeover->Stop();
        s.explorer_takeover.reset();
    }
    if (s.explorer_takeover) s.explorer_takeover->SetTargets(targets);
}

namespace {

// Explorer held the foreground; the takeover request arrives while it still
// does, so share its input state long enough to take the foreground over.
void BringToFront(HWND hwnd) {
    const HWND foreground = GetForegroundWindow();
    if (foreground == hwnd) return;
    const DWORD self = GetCurrentThreadId();
    const DWORD other = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
    const bool attached = other && other != self && AttachThreadInput(self, other, TRUE);
    SetForegroundWindow(hwnd);
    BringWindowToTop(hwnd);
    if (attached) AttachThreadInput(self, other, FALSE);
}

bool SameFolder(const std::wstring& a, const std::wstring& b) {
    return path::EqualInsensitive(path::StripExtendedPathPrefix(fs::NormalizePath(a)),
                                  path::StripExtendedPathPrefix(fs::NormalizePath(b)));
}

} // namespace

// Adds `name` to the selection instead of replacing it: the shell sends one
// SelectItem per item when a program selects several files.
void AddNameToSelection(AppState& s, app::Tab& tab, const std::wstring& name) {
    tab.pending_selected_names.push_back(name);
    tab.pending_selected_name = name;
    tab.pending_selection_revision = tab.selection_revision;
    tab.pending_ensure_selection_visible = true;
    if (!tab.snapshot) return;
    const auto& entries = *tab.snapshot;
    for (size_t i = 0; i < entries.size(); ++i) {
        const int index = static_cast<int>(i);
        if (_wcsicmp(entries[i].name.c_str(), name.c_str()) != 0 || !tab.EntryVisible(index)) continue;
        if (!tab.IsSelected(index)) tab.ToggleSelect(index);
        tab.pending_selection_revision = tab.selection_revision;
        EnsureRowVisible(s, tab, index);
        break;
    }
}

void SyncShellWindows(AppState& s) {
    SyncExplorerTakeover(s);
    std::vector<app::ShellWindowEntry> wanted;
    if (ShellWindowsEnabled(s)) {
        // Every window's panes (M4b), each registered with its own window.
        app::ForEachWindowSharingCore(s, [&](AppState& window) {
            ForEachPane(window, [&](app::Pane& pane) {
                const app::Tab* tab = pane.ActiveTab();
                if (!tab) return;
                // The fs layer's \\?\ paths mean nothing to the shell.
                std::wstring folder = path::StripExtendedPathPrefix(tab->current_path);
                // Explorer can reuse a registered This PC pane even after its desktop verb is restored.
                if (app::IsShellWindowPath(folder, s.appPrefs.integration_this_pc))
                    wanted.push_back({ShellPaneKey(pane, window.hwnd), std::move(folder), window.hwnd});
            });
        });
        // Windows are visited most recent first; a stable order keeps
        // switching windows from republishing an unchanged set.
        std::stable_sort(wanted.begin(), wanted.end(), [](const auto& a, const auto& b) {
            return reinterpret_cast<uintptr_t>(a.window) < reinterpret_cast<uintptr_t>(b.window);
        });
    }
    if (wanted == s.shell_windows_published) {
        // Published is delivery deduplication, not acknowledgement. The STA
        // retries COM failures; this only recovers a failed thread start.
        if (s.shell_windows) s.shell_windows->EnsureRunning();
        return;
    }
    app::TraceShellWindows(L"sync enabled=%d wanted=%zu first=%s", ShellWindowsEnabled(s) ? 1 : 0,
                           wanted.size(), wanted.empty() ? L"" : wanted.front().path.c_str());
    if (!s.shell_windows) {
        if (wanted.empty()) return;
        // Entries name their own windows; the host outlives every one of them.
        s.shell_windows = std::make_unique<app::ShellWindowRegistry>(ServiceWindow(s), WM_SHELL_SELECT);
    }
    s.shell_windows->Publish(wanted);
    s.shell_windows_published = std::move(wanted);
}

void StopShellWindows(AppState& s) {
    s.single_instance.SetRevealEnabled(false);
    s.core.win_e_hotkey.reset();
    if (s.explorer_takeover) s.explorer_takeover->Stop();
    s.explorer_takeover.reset();
    if (s.shell_windows) s.shell_windows->Stop();
    s.shell_windows.reset();
    s.shell_windows_published.clear();
}

void HandleShellSelect(AppState& s, const app::ShellSelectRequest& request) {
    // The COM view posts asynchronously. Integration may have been disabled
    // (or the pane unpublished) since the shell found that view.
    if (std::none_of(s.shell_windows_published.begin(), s.shell_windows_published.end(),
        [&](const auto& entry) { return entry.key == request.key && entry.window == s.hwnd; })) return;
    size_t layout_index = 0;
    app::Pane* target = nullptr;
    for (size_t i = 0; i < s.window_tabs.items.size() && !target; ++i) {
        if (!s.window_tabs.items[i]) continue;
        for (auto& pane : s.window_tabs.items[i]->panes) {
            if (pane && ShellPaneKey(*pane, s.hwnd) == request.key) {
                layout_index = i;
                target = pane.get();
                break;
            }
        }
    }
    app::TraceShellWindows(L"select request key=%llx path=%s flags=0x%x found=%d",
                           static_cast<unsigned long long>(request.key), request.path.c_str(), request.flags,
                           target ? 1 : 0);
    if (!target) return;   // pane closed after the shell looked it up

    const auto origin = app::CaptureLocationActivation();
    if (layout_index != s.window_tabs.active) SwitchTab(s, layout_index);
    FocusPane(s, target);
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;

    std::wstring folder;
    std::wstring leaf;
    // This PC (drives) or a share root: showing the pane is all there is.
    if (app::SplitShellItemPath(request.path, folder, leaf) && !tab->current_path.empty()) {
        if (!SameFolder(folder, tab->current_path)) {
            NavigateTo(s, folder);
            tab = ActiveTab(s);
            if (!tab) return;
        }
        // SVSI_EDIT (rename) still only selects.
        if (request.flags & SVSI_DESELECTOTHERS) SelectNameInTab(s, *tab, leaf);
        else AddNameToSelection(s, *tab, leaf);
    }
    // This is a request for an existing pane, not a fresh launch from the
    // tray. A fresh-start restore could discard the very pane being shown.
    s.hidden_to_tray = false;
    s.compositor.ForceFullFrame();
    RevealWindow(s);
    app::FinishLocationActivation(s.hwnd, origin);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

static std::vector<std::pair<std::wstring, ULONGLONG>> native_permission_folders;
void OpenNativePermissionFolder(AppState& s, const std::wstring& folder) {
    const auto now = GetTickCount64();
    std::erase_if(native_permission_folders, [now](const auto& item) { return item.second <= now; });
    const auto target = path::FriendlyPathText(folder);
    const DWORD error = shell_open_entry::OpenNative(target);
    if (!error) {
        native_permission_folders.emplace_back(target, now + 30000);
    } else {
        diagnostics::runtime::Event("permission_explorer_launch_failed", {{"win32_error", error}});
        wchar_t system_text[512]{};
        FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0,
                       system_text, ARRAYSIZE(system_text), nullptr);
        const auto message = target + L"\n" + system_text + L" (" + std::to_wstring(error) + L")";
        MessageBoxW(s.hwnd, message.c_str(), l10n::Get(l10n::StringId::CannotOpen).c_str(), MB_OK | MB_ICONERROR);
    }
}

ExternalOpenResult HandleExplorerTakeover(AppState& mru, const app::ExplorerOpenContext& request) {
    for (const auto& [folder, until] : native_permission_folders)
        if (GetTickCount64() < until && path::EqualInsensitive(folder, path::FriendlyPathText(request.folder))) return {};
    const bool isolated_rollback_probe = mru.isolatedTest &&
        GetEnvironmentVariableW(L"PULSE_TEST_EXPLORER_ROLLBACK_ONLY", nullptr, 0) != 0;
    if (!request.handoff || (!ExplorerTargets(mru).Allows(request.folder) && !isolated_rollback_probe) ||
        GetTickCount64() >= request.handoff->deadline_tick ||
        request.handoff->state != app::HandoffState::Pending) return {};
    AppState* target = !ExternalOpenWindowBusy(mru) ? &mru : nullptr;
    mru.core.windows.ForEach([&](HWND, AppState& window) {
        if (!target && !ExternalOpenWindowBusy(window)) target = &window;
    });
    if (!target) {
        request.handoff->diagnostics.Emit(app::HandoffPhase::Deferred);
        return {ExternalOpenStatus::Deferred, nullptr};
    }
    app::TraceShellWindows(L"takeover request folder=[%s] names=%zu", request.folder.c_str(), request.names.size());
    // A takeover owns a fresh layout. Ordinary external-open routing may
    // activate an existing folder or promote a batch, neither is reversible.
    // Keep the transaction outside the navigation lease, which loading can reset.
    auto transaction = std::make_unique<app::ExplorerOpenTransaction>();
    transaction->handoff = request.handoff;
    transaction->path = request.folder;
    transaction->previous_layout = target->window_tabs.Active();
    AppState& s = *target;
    const size_t previous_index = s.window_tabs.active;
    ExplorerTakeoverProbeDelivery(mru, request.handoff, "open-before");
    auto& layout = s.window_tabs.NewTabAtLocation(s.window_tabs.items.size(), request.folder);
    layout.explorer_transaction = std::move(transaction);
    s.window_tabs.active = previous_index;
    app::Tab* tab = layout.ActiveFolder();
    if (!tab) return {};
    // Start the model's navigation directly: OpenTabAt would bind the new
    // layout, update visible UI and even remove an existing settings page.
    StartLoadingPath(s, *tab, request.folder);
    layout.explorer_transaction->path = tab->current_path;
    ExplorerTakeoverProbeDelivery(mru, request.handoff, "open-after");
    if (!tab || !SameFolder(tab->current_path, request.folder)) {
        return {};
    }
    // StartLoadingPath queues a real enumeration even when a cache exists.
    auto lease = std::make_unique<app::ExplorerNavigationLease>();
    lease->handoff = request.handoff;
    lease->path = tab->current_path;
    lease->generation = tab->pending_generation;
    lease->names = request.names;
    lease->initial_selection_revision = tab->selection_revision;
    if (!lease->generation) return {};
    tab->explorer_handoff = std::move(lease);
    tab->pending_selected_names = request.names;
    tab->pending_selection_revision = tab->selection_revision;
    tab->pending_selected_name = request.names.empty() ? L"" : request.names.front();
    tab->pending_ensure_selection_visible = !request.names.empty();
    ExplorerTakeoverProbeNavigation(s, tab, "lease-attached");
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return {ExternalOpenStatus::Dispatched, &s};
}

static std::wstring ExplorerItemKey(const app::Tab& tab, int index) {
    const auto& entry = tab.EntryAt(index);
    if (app::ExplorerNamespaceSelection(tab.current_path))
        return app::ExplorerNamespaceItemKey(tab.current_path.empty() ? entry.full_path : entry.recycle_path);
    return entry.name;
}

std::vector<std::wstring> ApplyExplorerListingSelection(app::Tab& tab) {
    const auto& names = tab.explorer_handoff->names;
    if (names.empty()) {
        tab.ClearSelection();
        return {};
    }
    if (app::ExplorerNamespaceSelection(tab.current_path)) {
        const std::unordered_set<std::wstring> expected(names.begin(), names.end());
        std::vector<int> indices;
        for (int i = 0; static_cast<size_t>(i) < tab.EntryCount(); ++i) {
            if (tab.EntryVisible(i) && expected.contains(ExplorerItemKey(tab, i))) indices.push_back(i);
        }
        tab.SelectIndices(indices);
    }
    std::vector<std::wstring> selected;
    for (int index : tab.SelectedIndices()) {
        if (index >= 0 && static_cast<size_t>(index) < tab.EntryCount() && tab.EntryVisible(index))
            selected.push_back(ExplorerItemKey(tab, index));
    }
    return selected;
}

void CompleteExplorerNavigation(app::Tab& tab, uint64_t generation, bool success) {
    auto* lease = tab.explorer_handoff.get();
    if (!lease || lease->generation != generation) return;
    if (!success || tab.current_path != lease->path || !tab.snapshot || tab.net_readonly) {
        lease->handoff->diagnostics.Emit(app::HandoffPhase::Rejected, 4,
            (!success ? 1u : 0u) | (tab.current_path != lease->path ? 2u : 0u) |
            (!tab.snapshot ? 4u : 0u) | (tab.net_readonly ? 8u : 0u));
        tab.explorer_handoff.reset();
        return;
    }
    const auto selected = ApplyExplorerListingSelection(tab);
    const auto now = GetTickCount64();
    if (lease->RecordListing(tab.current_path, generation, true, selected, now))
        lease->Prepared(tab.current_path, tab.pending_generation, tab.applied_generation, selected, now);
}

namespace {
bool ExplorerSelection(AppState& state, app::Tab& tab, std::vector<std::wstring>& selected) {
    for (int index : tab.SelectedIndices()) {
        if (index < 0 || static_cast<size_t>(index) >= tab.EntryCount() || !tab.EntryVisible(index)) {
            if (tab.explorer_handoff) {
                ExplorerTakeoverProbeNavigation(state, &tab, "selection-not-visible", static_cast<unsigned>(index));
                tab.explorer_handoff->handoff->diagnostics.Emit(app::HandoffPhase::Rejected, 5);
                tab.explorer_handoff->handoff->Cancel();
            }
            return false;
        }
        selected.push_back(ExplorerItemKey(tab, index));
    }
    return true;
}
void TraceFrameOnce(AppState& s, app::Tab* tab, unsigned bit, const char* reason, unsigned detail) {
    if (!tab || !tab->explorer_handoff) return;
    static std::weak_ptr<app::ExplorerHandoff> last;
    static unsigned seen = 0;
    const auto handoff = tab->explorer_handoff->handoff;
    if (last.lock() != handoff) { last = handoff; seen = 0; }
    if (seen & bit) return;
    seen |= bit;
    ExplorerTakeoverProbeNavigation(s, tab, reason, detail);
}
bool PresentedPane(AppState& s, app::Tab* tab) {
    if (!IsWindowVisible(s.hwnd) || IsIconic(s.hwnd)) return false;
    const auto* layout = s.window_tabs.Active();
    if (!layout) return false;
    for (auto* pane : layout->VisiblePanes()) if (pane && pane->ActiveTab() == tab) return true;
    return false;
}
void SettleExplorerTransactions(AppState& s) {
    for (size_t i = 0; i < s.window_tabs.items.size();) {
        auto& layout = *s.window_tabs.items[i];
        auto* transaction = layout.explorer_transaction.get();
        if (!transaction) { ++i; continue; }
        const auto state = transaction->handoff->state.load();
        if (state == app::HandoffState::Closed) {
            transaction->handoff->diagnostics.Emit(app::HandoffPhase::Committed);
            // Only observed destruction of the native source commits this page.
            layout.explorer_transaction.reset();
            RememberLayoutFocus(s);
            s.window_tabs.active = i;
            BindCurrentLayout(s);
            // Bypass fresh-start deletion of existing tabs on tray restoration.
            s.hidden_to_tray = false;
            const auto origin = app::CaptureLocationActivation();
            RevealWindow(s);
            app::FinishLocationActivation(s.hwnd, origin);
            if (auto* tab = ActiveTab(s); tab && tab->selected_index >= 0)
                EnsureRowVisible(s, *tab, tab->selected_index);
            InvalidateRect(s.hwnd, nullptr, FALSE);
            ++i; continue;
        }
        if (state != app::HandoffState::Cancelled && state != app::HandoffState::Expired) {
            ++i; continue;
        }
        const auto* tab = layout.ActiveFolder();
        // Never erase content the user has started using, or a modified layout.
        const bool untouched = !transaction->user_interacted &&
            !layout.pinned && layout.panes.size() == 1 && tab && tab->current_path == transaction->path;
        const void* previous = transaction->previous_layout;
        const bool was_active = s.window_tabs.Active() == &layout;
        transaction->handoff->diagnostics.Emit(app::HandoffPhase::Rollback, static_cast<uint64_t>(state),
            untouched && s.window_tabs.items.size() > 1);
        layout.explorer_transaction.reset();
        if (!untouched || s.window_tabs.items.size() <= 1) { ++i; continue; }
        app::TraceShellWindows(L"takeover rollback tab=%zu", i);
        RememberLayoutFocus(s);
        // Rollback is not a user close: do not add a failed transfer to reopen history.
        s.window_tabs.CloseTab(i);
        if (was_active) {
            for (size_t j = 0; j < s.window_tabs.items.size(); ++j) {
                if (s.window_tabs.items[j].get() == previous) {
                    s.window_tabs.active = j;
                    break;
                }
            }
        }
        BindCurrentLayout(s);
        InvalidateRect(s.hwnd, nullptr, FALSE);
    }
}
}
void TickExplorerPresentation(AppState& s) {
    SettleExplorerTransactions(s);
    const auto now = GetTickCount64();
    ForEachPane(s, [&](app::Pane& pane) {
        auto* tab = pane.ActiveTab();
        if (tab && tab->explorer_handoff) {
            auto& lease = *tab->explorer_handoff;
            const auto phase = lease.handoff->state.load();
            if (phase != app::HandoffState::Closed) {
                // A background page has no presentation evidence yet. Validate
                // only its navigation while the STA decides/finishes closing.
                lease.Retain(tab->current_path, tab->pending_generation, tab->applied_generation, true, now);
                return;
            }
            std::vector<std::wstring> selected;
            if (!ExplorerSelection(s, *tab, selected)) return;
            const auto before = tab->explorer_handoff->handoff->state.load();
            const bool visible = PresentedPane(s, tab);
            tab->explorer_handoff->Presented(tab->current_path, tab->pending_generation, tab->applied_generation,
                selected, visible, false, now);
            if (before != tab->explorer_handoff->handoff->state.load()) {
                const char* reason = now >= lease.handoff->deadline_tick ? "tick-expired" : !visible ? "tick-not-visible" :
                    tab->current_path != lease.path ? "tick-path-changed" : tab->pending_generation && tab->pending_generation != lease.generation ?
                    "tick-new-pending" : !tab->pending_generation && tab->applied_generation != lease.generation ? "tick-new-applied" : "tick-selection-changed";
                ExplorerTakeoverProbeNavigation(s, tab, reason);
            }
        }
    });
    // Retain can expire a handoff during this tick. Roll it back before the
    // next observer sees the terminal state, rather than one timer later.
    SettleExplorerTransactions(s);
}
ExplorerFrame CaptureExplorerFrame(AppState& s, const ui::WindowViewModel& vm) {
    ExplorerFrame frame;
    if (vm.settings_open) {
        ForEachPane(s, [&](app::Pane& pane) { TraceFrameOnce(s, pane.ActiveTab(), 128u, "capture-settings-overlay", 1); });
        return frame;
    }
    const auto* layout = s.window_tabs.Active();
    if (!layout) return frame;
    const auto panes = layout->VisiblePanes();
    if (panes.size() != vm.pane_slots.size()) {
        for (auto* pane : panes) if (pane) TraceFrameOnce(s, pane->ActiveTab(), 128u, "capture-pane-count-mismatch",
            (static_cast<unsigned>(panes.size()) << 16) | static_cast<unsigned>(vm.pane_slots.size()));
        return frame;
    }
    for (size_t i = 0; i < panes.size(); ++i) {
        const auto& slot = vm.pane_slots[i];
        const auto& rect = slot.rect;
        auto* tab = panes[i] ? panes[i]->ActiveTab() : nullptr;
        if (tab && tab->explorer_handoff) {
            const unsigned gates = (tab->explorer_handoff->listing_complete ? 1u : 0u) | (!tab->loading ? 2u : 0u) |
                (rect.right > rect.left && rect.bottom > rect.top ? 4u : 0u) | (tab->snapshot ? 8u : 0u) |
                (slot.pane.snapshot == tab->snapshot ? 16u : 0u);
            TraceFrameOnce(s, tab, 1u, "capture-first-gates", gates);
            if (tab->explorer_handoff->listing_complete) TraceFrameOnce(s, tab, 2u, "capture-listed-gates", gates);
        }
        if (tab && tab->explorer_handoff && tab->explorer_handoff->listing_complete &&
            tab->explorer_handoff->handoff->state == app::HandoffState::Closed &&
            !tab->loading && rect.right > rect.left && rect.bottom > rect.top &&
            tab->snapshot && slot.pane.snapshot == tab->snapshot) {
            // Both tree walks are first-then-second; animation only changes
            // rectangles. Also verify the immutable listing and rendered row
            // mapping, rather than trusting ordinal correspondence alone.
            bool selection_visible = true;
            for (int index : tab->SelectedIndices()) {
                const int row = slot.pane.ViewIndex(index);
                if (!tab->EntryVisible(index) || row < 0 || static_cast<size_t>(row) >= slot.pane.EntryCount() ||
                    slot.pane.SourceIndex(row) != index || !slot.pane.IsRowSelected(index)) {
                    selection_visible = false; break;
                }
            }
            TraceFrameOnce(s, tab, selection_visible ? 4u : 8u, "capture-selection", selection_visible ? 1u : 0u);
            if (selection_visible) frame.push_back({tab, tab->applied_generation, tab->selection_revision});
        }
    }
    return frame;
}
void CompleteExplorerFrame(AppState& s, const ExplorerFrame& frame, bool presented) {
    TickExplorerPresentation(s);
    ForEachPane(s, [&](app::Pane& pane) {
        auto* tab = pane.ActiveTab();
        if (!tab || !tab->explorer_handoff || tab->explorer_handoff->handoff->state != app::HandoffState::Closed) return;
        if (!presented) {
            TraceFrameOnce(s, tab, 16u, "frame-not-presented", static_cast<unsigned>(frame.size()));
            tab->explorer_handoff->handoff->Cancel(); return;
        }
        const auto found = std::find_if(frame.begin(), frame.end(), [&](const auto& item) {
            return item.tab == tab && item.generation == tab->applied_generation && item.selection_revision == tab->selection_revision;
        });
        if (found == frame.end()) { TraceFrameOnce(s, tab, 32u, "frame-no-matching-evidence", static_cast<unsigned>(frame.size())); return; }
        std::vector<std::wstring> selected;
        if (!ExplorerSelection(s, *tab, selected)) return;
        const bool acknowledged = tab->explorer_handoff->Presented(tab->current_path, tab->pending_generation, tab->applied_generation,
            selected, PresentedPane(s, tab) && !tab->loading && tab->snapshot && !tab->net_readonly, presented, GetTickCount64());
        TraceFrameOnce(s, tab, 64u, "frame-ack-result", acknowledged ? 1u : 0u);
        ExplorerTakeoverProbePresented(s, tab, acknowledged);
    });
}

} // namespace pulse
