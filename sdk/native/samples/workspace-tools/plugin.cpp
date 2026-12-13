#include <pulse/app.hpp>
#include "strings.gen.hpp"
#include <array>

using namespace pulse::sdk;

class WorkspaceTools final : public App {
public:
    using App::App;

    PulseStatus OnStart() override {
        if (!Workspace() || !Actions()) return PULSE_OK;
        const auto counts = Command("counts", strings::Counts()).Anything().Background()
            .Toolbar().ContextMenu(false).Run([this](const Selection&) { Counts(); });
        if (counts != PULSE_OK) return counts;
        const auto filter = Command("toggle-csv", strings::Csv()).Anything().Background()
            .Run([this](const Selection&) { Filter(); });
        if (filter != PULSE_OK) return filter;
        if (Workspace()->SupportsEvents()) {
            // V3 hosts and headless fixtures can still use the commands without live updates.
            (void)Workspace()->Subscribe([this](const PulseActionWorkspaceEvent& event) {
                SyncCommands(event.active_tab);
            }, observation_, PULSE_WORKSPACE_TABS | PULSE_WORKSPACE_LAYOUT |
                              PULSE_WORKSPACE_FOCUS | PULSE_WORKSPACE_DIRECTORY);
        }
        if (!Columns()) return PULSE_OK;

        ColumnSpec spec;
        spec.id = "range";
        spec.title = Text(strings::Column());
        spec.applies_to = PULSE_COLUMN_APPLIES_FILES;
        // Resolve the language on the UI thread. Only immutable values enter the worker.
        std::array labels{Text(strings::Empty()), Text(strings::Small()), Text(strings::Large())};
        const auto column = AddColumn(spec, [labels](const ColumnItem& item) -> std::optional<ColumnText> {
            const size_t bucket = !item.size_bytes ? 0 : item.size_bytes <= 1048576 ? 1 : 2;
            ColumnText value;
            value.text = value.group_label = labels[bucket];
            value.sort_number = static_cast<int64_t>(bucket);
            return value;
        });
        if (column != PULSE_OK) return column;
        return Command("by-range", strings::Group()).Anything().Background()
            .Run([this](const Selection&) {
                ActionViewPage page;
                if (Actions()->ViewRead(page, 0, 0, 1) != PULSE_OK ||
                    Workspace()->SetGroup(page.revision, PULSE_ACTION_GROUP_COLUMN, "range") != PULSE_OK)
                    Toast(Text(strings::ShowColumn()), Tone::Warning);
            });
    }

    void OnStop() override { observation_.Reset(); }

private:
    WorkspaceSubscription observation_;
    bool enabled_ = true;

    void SyncCommands(uint32_t active_tab) {
        WorkspaceTab tab;
        if (active_tab == UINT32_MAX || Workspace()->ReadTab(active_tab, tab) != PULSE_OK) return;
        for (const auto& pane : tab.panes) {
            if (!pane.focused) continue;
            const bool ready = pane.loaded_directory && !pane.loading;
            if (ready == enabled_) return;
            if (auto* filter = FindCommand("toggle-csv")) filter->SetEnabled(ready);
            if (auto* group = FindCommand("by-range")) group->SetEnabled(ready);
            enabled_ = ready;
            return;
        }
    }

    void Counts() {
        PulseTabState current{};
        WorkspaceTab tab;
        if (Actions()->TabQueryState(current) != PULSE_OK ||
            Workspace()->ReadTab(current.active_index, tab) != PULSE_OK) {
            Toast(Text(strings::Unavailable()), Tone::Warning);
            return;
        }
        std::string detail;
        for (uint32_t i = 0; i < tab.panes.size(); ++i) {
            if (i) detail += "   ";
            detail += (tab.panes[i].focused ? "*" : "") + std::to_string(i + 1) + " = ";
            ActionViewPage page;
            // One row suffices to obtain the full visible count without changing focus.
            detail += Workspace()->ReadPane(tab.tab, i, page, 0, 0, 1) == PULSE_OK
                ? std::to_string(page.total) : "-";
        }
        Toast(Text(strings::Visible()), Tone::Info, detail);
    }

    void Filter() {
        ActionViewPage page;
        if (Actions()->ViewRead(page, 0, 0, 1) != PULSE_OK) {
            Toast(Text(strings::Unavailable()), Tone::Warning);
            return;
        }
        if (!page.filter.empty() && page.filter != "*.csv") {
            Toast(Text(strings::ClearFirst()), Tone::Warning);
            return;
        }
        if (Workspace()->SetFilter(page.revision, page.filter.empty() ? "*.csv" : "") != PULSE_OK)
            Toast(Text(strings::Unavailable()), Tone::Warning);
    }
};

PULSE_APP(WorkspaceTools)
