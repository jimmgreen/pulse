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
        if (filter != PULSE_OK || !Columns()) return filter;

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

private:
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
