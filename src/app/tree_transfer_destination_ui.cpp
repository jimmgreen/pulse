#include "tree_transfer_destination.h"
#include "app_internal.h"
#include "app_ops_ui.h"
#include "arrival_select.h"
#include "../common/localization.h"
#include "../common/runtime_log.h"
#include "../ui/confirm_dialog.h"
#include "../ops/portable_transfer_policy.h"

namespace pulse {
app::TreeTransferDestinations TreeTransferDestinationsForTab(const app::Tab& tab) {
    std::vector<app::TreeDestinationRow> rows;
    if (tab.TreeEntries()) for (int index : tab.SelectedIndices()) {
        if (index < 0 || static_cast<size_t>(index) >= tab.EntryCount()) continue;
        const auto& entry = tab.EntryAt(static_cast<size_t>(index));
        rows.push_back({EntryFullPath(tab, index), entry.is_dir, tab.tree->IsPlaceholder(static_cast<size_t>(index))});
    }
    return app::ResolveTreeTransferDestinations(tab.TreeEntries() != nullptr, tab.current_path, rows);
}
bool SubmitTreeTransfer(AppState& s, const std::vector<std::wstring>& sources,
                        const app::TreeTransferDestinations& targets, bool move,
                        app::Pane* pane, bool* moved) {
    if (moved) *moved = false;
    using I = l10n::StringId;
    FILETIME now{}; GetSystemTimeAsFileTime(&now);
    const uint64_t group = (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    const bool preserve_source = move && !targets.invalid && targets.folders.size() == 1 &&
        ops::PreservePortableSource(sources, targets.folders.front());
    auto plan = app::PlanTreeTransfer(sources, targets, move && !preserve_source, true, group);
    if (!plan.invalid_target.empty()) {
        ui::ConfirmDialogSpec error;
        error.title = l10n::Get(I::Copy);
        error.message = targets.invalid || plan.invalid_target == L"?"
            ? l10n::Get(I::TreeTransferInvalidTargets)
            : l10n::Get(I::CannotCopyOrMoveAFolderIntoItself) + plan.invalid_target;
        error.single_button = true;
        ui::ShowConfirmDialog(s.hwnd, error, s.darkMode, s.accentColor);
        return false;
    }
    if (plan.requests.empty()) return false;
    if (preserve_source) {
        ui::ConfirmDialogSpec copy;
        copy.title = l10n::Get(I::OpMoveFailed);
        copy.message = l10n::Get(I::TryInstead) + L" " + l10n::Get(I::Copy);
        copy.confirm_text = l10n::Get(I::Copy);
        copy.default_choice = ui::ConfirmChoice::Cancel;
        if (!ui::ShowConfirmDialog(s.hwnd, copy, s.darkMode, s.accentColor)) return false;
    }
    const bool fanout = plan.requests.size() > 1;
    const auto submitted = app::SubmitTreeTransferPlan(std::move(plan), [&] {
        const auto confirm = BuildTreeTransferConfirmation(targets);
        return ui::ShowConfirmDialog(s.hwnd, confirm, s.darkMode, s.accentColor);
    }, [&](ops::OpRequest request) {
        if (fanout) request.undo_label = l10n::Get(I::TreeTransferCopyAllAction);
        uint64_t task = 0;
        if (!SubmitWithConflictResolution(s, std::move(request), &task)) return false;
        if (preserve_source)
            diagnostics::runtime::Event("portable_move_kept_source", {{"task", task}, {"route", 1}});
        ArmArrivalSelection(s, pane, task, 0);
        WatchQueuedTransfer(s, task);
        return true;
    });
    if (moved) *moved = submitted && move && !preserve_source && targets.folders.size() == 1;
    return submitted != 0;
}
}
