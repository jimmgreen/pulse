// Test-only DLL. Run with tools/extensions/test_native_view_selection.py.
#include <pulse/app.hpp>
#include <pulse/folder_compare.hpp>
#include <pulse/messaging.hpp>
#include <pulse/panel.hpp>
#include <windows.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <set>

using namespace pulse::sdk;

class ViewProbe final : public App {
public:
    using App::App;

    PulseStatus OnStart() override {
        wchar_t profile[32768]{};
        const auto length = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", profile, ARRAYSIZE(profile));
        if (!length || length >= ARRAYSIZE(profile) || !GetEnvironmentVariableW(L"PULSE_TEST_VIEW_SELECTION", nullptr, 0))
            return PULSE_ERROR_STATE;
        output_ = std::filesystem::path(profile) / L"view-selection.txt";
        if (!Check(Actions() != nullptr, "query actions")) return PULSE_ERROR_UNAVAILABLE;
        const auto panel = PanelClient::TryQuery(HostApi());
        if (!Check(panel && panel->SupportsV3() && Workspace(), "query mount and actions V3")) return PULSE_ERROR_ABI;
        if (!Check(messages_.Open(HostApi()) == PULSE_OK &&
                   messages_.Subscribe("view.ready", [](const Message&) {}, subscription_) == PULSE_OK,
                   "register an event subscription during startup")) return PULSE_ERROR_STATE;
        ColumnSpec spec;
        spec.id = "testsize";
        spec.title = "Size class";
        if (!Check(AddColumn(spec, [](const ColumnItem& item) -> std::optional<ColumnText> {
            ColumnText value;
            value.text = std::to_string(item.size_bytes);
            value.group_label = item.size_bytes ? "Data" : "Empty";
            return value;
        }) == PULSE_OK, "register custom grouping column")) return PULSE_ERROR_STATE;
        if (!Check(Workspace()->SupportsEvents() &&
                   Workspace()->Subscribe([this](const PulseActionWorkspaceEvent& event) { OnWorkspace(event); },
                                          observation_) == PULSE_OK && !initial_,
                   "register workspace listener without calling it inline")) return PULSE_ERROR_STATE;
        const auto status = OnFolderChange([this](const FolderContext& folder) {
            if (!started_ && !folder.loading) Post([this] { StartWhenReady(); });
        });
        if (status != PULSE_OK) return status;
        return Post([this] { StartWhenReady(); });
    }

    void OnStop() override {
        observation_.Reset();
        subscription_.Reset();
        if (output_.empty()) return;
        std::ofstream report(output_, std::ios::binary);
        report << log_ << (done_ ? "complete\n" : "incomplete\n");
    }

private:
    enum class Phase { Idle, WaitSplit, WaitFilter };
    Phase phase_ = Phase::Idle;
    WorkspaceSubscription observation_;
    bool initial_ = false;
    uint64_t sequence_ = 0;
    uint32_t original_ = 0;
    Messaging messages_;
    MessageRegistration subscription_;
    std::filesystem::path output_;
    bool started_ = false, done_ = false;
    std::string log_;

    bool Check(bool ok, const char* label) {
        log_ += std::string(ok ? "[PASS] " : "[FAIL] ") + label + "\n";
        return ok;
    }

    bool Selected(std::set<std::string> expected) {
        const auto actual = CurrentSelection();
        if (!actual || actual->items.size() != expected.size()) return false;
        for (const auto& item : actual->items)
            if (!expected.erase(item.name)) return false;
        return expected.empty();
    }

    void StartWhenReady() {
        if (started_ || !initial_) return;
        const auto folder = CurrentFolder();
        if (!folder || folder->loading || folder->directory.empty()) return;
        started_ = true;
        ActionViewPage page;
        const auto status = Actions()->ViewRead(page);
        log_ += "read=" + std::to_string(status) + " total=" + std::to_string(page.total) + "\n";
        if (!Check(status == PULSE_OK && page.total == 305 && page.items.size() == 256 &&
                   page.HasMore(), "real directory with a second page")) return;
        const auto start = SelectMatching([](const ActionViewItem& item) {
            return !item.Directory() && !item.Reparse() && !item.size_bytes;
        }, PULSE_ACTION_SELECT_REPLACE, [this](PulseStatus result, uint32_t matches) {
            if (!Check(result == PULSE_OK && matches == 3 && Selected({"a.txt", "z.TXT", "空白.txt"}),
                       "select empty files across pages and read back through pulse.context")) return;
            CheckEdits();
        });
        Check(start == PULSE_OK, "start asynchronous predicate");
    }

    void CheckWorkspace() {
        uint32_t delivered = 1;
        if (!Check(messages_.Publish("view.ready", "ok", {}, &delivered) == PULSE_OK && !delivered,
                   "active event bus does not echo to the sender")) return;
        auto* workspace = Workspace();
        auto* actions = Actions();
        PulseTabState initial{};
        WorkspaceTab tab;
        ActionViewPage page;
        if (!Check(actions->TabQueryState(initial) == PULSE_OK &&
                   workspace->ReadTab(initial.active_index, tab) == PULSE_OK && tab.active &&
                   tab.panes.size() == 1 && tab.panes.front().loaded_directory,
                   "read current tab and pane metadata")) return;
        if (!Check(actions->TabDuplicate() == PULSE_OK && workspace->ReadTab(initial.active_index, tab) == PULSE_OK &&
                   !tab.active && tab.tab_count == initial.count + 1 &&
                   workspace->ReadPane(initial.active_index, 0, page) == PULSE_OK && page.total == 305 &&
                   workspace->ReadPane(initial.active_index, 0, page, page.revision, page.NextOffset()) == PULSE_OK &&
                   page.items.size() == 49 && actions->SelectionApply(page.revision, {}) == PULSE_ERROR_STATE,
                   "page through an inactive tab without mutating selection")) return;
        PulseTabState after{};
        if (!Check(actions->TabQueryState(after) == PULSE_OK && after.active_index != initial.active_index &&
                   actions->SetLayout(PULSE_ACTION_LAYOUT_TWO_VERTICAL) == PULSE_OK &&
                   workspace->ReadTab(after.active_index, tab) == PULSE_OK && tab.panes.size() == 2 &&
                   tab.panes[0].focused != tab.panes[1].focused,
                   "read both split panes without switching focus")) return;
        original_ = initial.active_index;
        phase_ = Phase::WaitSplit;
    }

    void OnWorkspace(const PulseActionWorkspaceEvent& change) {
        if (!Check(change.sequence > sequence_, "monotonic workspace event sequence")) return;
        sequence_ = change.sequence;
        if (change.changes == PULSE_WORKSPACE_INITIAL) {
            initial_ = true;
            Check(change.changed_tab == UINT32_MAX, "deferred initial workspace event");
            Post([this] { StartWhenReady(); });
        } else if (phase_ == Phase::WaitSplit && (change.changes & PULSE_WORKSPACE_TABS)) {
            WorkspaceTab current;
            if (!Check((change.changes & PULSE_WORKSPACE_LAYOUT) && change.tab_count >= 2 &&
                       change.active_tab != original_ && Workspace()->ReadTab(change.active_tab, current) == PULSE_OK &&
                       current.panes.size() == 2, "tab and split event can read the new layout")) return;
            phase_ = Phase::Idle;
            Post([this] { CheckComparison(); });
        } else if (phase_ == Phase::WaitFilter && (change.changes & PULSE_WORKSPACE_VIEW)) {
            if (!Check(change.active_tab == original_, "filter event reports the active tab")) return;
            phase_ = Phase::Idle;
            observation_.Reset();
            Post([this] { CheckFilter(); });
        }
    }

    FolderCompare comparison_;
    void CheckComparison() {
        const auto status = comparison_.Begin(HostApi());
        log_ += "compare=" + std::to_string(status) + " rows=" + std::to_string(comparison_.Total()) + "\n";
        if (!Check(status == PULSE_OK, "compare the live split panes")) return;
        ComparePage();
    }

    void ComparePage() {
        if (!comparison_.Ready()) {
            const auto previous = comparison_.Scanned();
            const auto status = comparison_.Step(128);
            if (status != PULSE_OK || comparison_.Scanned() <= previous) {
                Check(false, "comparison made no progress");
                return;
            }
            Post([this] { ComparePage(); });
            return;
        }
        if (!Check(comparison_.Scanned() == comparison_.Total() && comparison_.Total() >= 305 &&
                   !comparison_.Rows().empty(), "paged comparison completes without changing focus")) return;
        ActionViewPage page;
        if (!Check(Actions()->TabActivate(original_) == PULSE_OK &&
                   comparison_.SelectDifferences() == PULSE_ERROR_STATE, "changed tab rejects comparison selection")) return;
        if (!Check(Actions()->ViewRead(page) == PULSE_OK && Workspace()->SetFilter(page.revision, "*.csv") == PULSE_OK,
                   "apply a focused filter")) return;
        phase_ = Phase::WaitFilter;
    }

    void CheckFilter() {
        ActionViewPage filtered;
        const auto read = Actions()->ViewRead(filtered);
        log_ += "filtered=" + std::to_string(read) + " total=" + std::to_string(filtered.total) + "\n";
        if (!Check(read == PULSE_OK && filtered.total == 1 && filtered.items.size() == 1 &&
                   filtered.items.front().name == "nonempty.csv" &&
                   Workspace()->SetFilter(filtered.revision, {}) == PULSE_OK,
                   "see the filtered result and clear the filter")) return;
        Post([this] {
            ActionViewPage restored;
            if (!Check(Actions()->ViewRead(restored) == PULSE_OK && restored.total == 305,
                       "clear restores all rows")) return;
            const auto group = Workspace()->SetGroup(restored.revision, PULSE_ACTION_GROUP_COLUMN, "testsize");
            log_ += "group=" + std::to_string(group) + "\n";
            done_ = Check(group == PULSE_OK, "apply the plugin column grouping rule");
        });
    }

    void CheckEdits() {
        ActionViewPage page;
        auto* actions = Actions();
        if (!Check(actions->ViewRead(page) == PULSE_OK && actions->ViewReveal(page.revision, 304) == PULSE_OK &&
                   Selected({"a.txt", "z.TXT", "空白.txt"}), "reveal last row without changing selection")) return;
        const std::array rows{0u};
        if (!Check(actions->SelectionApply(page.revision, rows) == PULSE_OK &&
                   Selected({page.items[0].name}), "replace by displayed row")) return;
        const auto add = SelectMatching([](const ActionViewItem&) { return true; }, PULSE_ACTION_SELECT_ADD,
            [this](PulseStatus result, uint32_t count) {
                if (!Check(result == PULSE_ERROR_STATE && !count && Selected({}),
                           "intervening selection change rejects a queued scan")) return;
                ActionViewPage current;
                if (!Check(Actions()->ViewRead(current) == PULSE_OK && !current.items.empty() &&
                           Actions()->SelectionApply(current.revision, std::array{0u}) == PULSE_OK,
                           "restore selection before testing no matches")) return;
                const auto empty = SelectMatching([](const ActionViewItem&) { return false; },
                    PULSE_ACTION_SELECT_REPLACE, [this, name = current.items[0].name](PulseStatus status, uint32_t matched) {
                        if (Check(status == PULSE_OK && !matched && Selected({name}),
                                  "zero matches preserve the original selection")) CheckWorkspace();
                    });
                Check(empty == PULSE_OK, "start no-match scan");
            });
        if (!Check(add == PULSE_OK && actions->SelectionClear() == PULSE_OK, "change selection before dispatch")) return;
    }
};

PULSE_APP(ViewProbe)
