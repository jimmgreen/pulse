#include "../../app/extensions/native/actions_workspace.h"
#include "../../app/entry_group.h"
#include <pulse/workspace.hpp>
#include <array>
#include <cstdio>
#include <thread>

using namespace pulse;
using namespace pulse::extensions;
using namespace pulse::extensions::native;

// No user profile or tag store for this in-memory listing fixture.
namespace pulse::app { std::wstring GetPulseDataDir() { return {}; } }

namespace {
int failures = 0;
void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}

struct Fixture {
    authorization::Registry registry;
    Manifest manifest;
    app::Pane pane;
    app::Pane* focused = &pane;
    ActionsView view, other_view;
    app::Pane other;
    int revealed = -1;
    bool live = true, legacy = false;
    ActionsAdapter adapter;
    sdk::ActionsClient client;

    CallerBinding Binding() {
        const authorization::PackageIdentity package{0, "view-test", "r1", 1};
        registry.SyncPackages({{package, true}});
        return *registry.CaptureBinding(package, *registry.RegisterOwner(1));
    }

    ActionsBackend Backend() {
        ActionsBackend backend;
        backend.live = [this](const CallerBinding& caller) { return live && registry.ValidateBinding(caller); };
        backend.can_read_view = [this](const CallerBinding&) { return AllowsActionView(manifest); };
        backend.can_read_workspace = [this](const CallerBinding&) { return AllowsActionWorkspace(manifest); };
        backend.workspace_read = [this](const CallerBinding&, uint32_t index, ActionWorkspaceResult& result) -> PulseStatus {
            if (index != 0) return PULSE_ERROR_ARGUMENT;
            result.info.tab_count = 1;
            const std::array panes{&pane, &other};
            return DescribeActionPanes(panes, focused, result);
        };
        backend.pane_read = [this](const CallerBinding&, uint32_t index, uint32_t slot, bool begin,
                                   uint32_t offset, uint32_t limit, ActionViewResult& out) -> PulseStatus {
            if (index != 0 || slot > 1) return PULSE_ERROR_ARGUMENT;
            return other_view.Read(slot ? &other : &pane, nullptr, begin, offset, limit, out);
        };
        backend.view_set_filter = [this](const CallerBinding&, const std::wstring& text) {
            ui::PaneViewModel model;
            const auto status = view.Validate(focused, nullptr, model);
            if (status == PULSE_OK) ApplyActionFilter(focused->view, text);
            return status;
        };
        backend.nav_back = [](const CallerBinding&) { return PULSE_OK; };
        backend.view_read = [this](const CallerBinding&, bool begin, uint32_t offset, uint32_t limit,
                                   ActionViewResult& out) { return view.Read(focused, nullptr, begin, offset, limit, out); };
        backend.view_reveal = [this](const CallerBinding&, uint32_t row) {
            return view.Reveal(focused, nullptr, row, revealed);
        };
        backend.selection_apply = [this](const CallerBinding&, uint32_t mode, std::span<const uint32_t> rows) {
            return view.Apply(focused, nullptr, mode, rows);
        };
        return backend;
    }

    sdk::Host Host() {
        return sdk::Host({sizeof(PulseHostV1), 1, this,
            [](void* ctx, PulseStringView name, uint32_t version, void* table, uint32_t size) -> PulseStatus {
                auto& f = *static_cast<Fixture*>(ctx);
                if (std::string_view(name.data, name.length) != PULSE_ACTIONS_INTERFACE) return PULSE_ERROR_UNAVAILABLE;
                if (f.legacy && version != 1) return PULSE_ERROR_ABI;
                return f.adapter.Query(version, table, size);
            }});
    }

    Fixture() : adapter(Binding(), Backend()) {
        manifest.resources = {"context.read", "files.readCurrentDirectory"};
        auto& tab = pane.view;
        tab.current_path = L"\\\\?\\UNC\\server\\share\\例子";
        tab.loading = false;
        auto rows = std::make_shared<std::vector<fs::DirEntry>>(5);
        (*rows)[0].name = L"alpha.txt";
        (*rows)[1].name = L"beta.txt";
        (*rows)[1].attrs = FILE_ATTRIBUTE_HIDDEN;
        (*rows)[2].name = L"gamma.dat";
        (*rows)[3].name = L"照片.txt";
        (*rows)[3].size = 0x100000002ull;
        (*rows)[3].mtime = {2, 1};
        (*rows)[3].ctime = {3, 0};
        (*rows)[3].atime = {4, 0};
        (*rows)[3].attrs = FILE_ATTRIBUTE_READONLY;
        (*rows)[4].name = L"资料";
        (*rows)[4].is_dir = (*rows)[4].is_reparse = true;
        tab.SetSnapshot(rows);
        tab.SelectOnly(3);
        client.Attach(Host());
    }
};

void Workspace() {
    Fixture f;
    auto api = sdk::WorkspaceClient::TryQuery(f.Host());
    Check(api.has_value(), "V3 workspace query");
    if (!api) return;
    sdk::WorkspaceTab tab;
    sdk::ActionViewPage page, focused;
    Check(api->ReadTab(0, tab) == PULSE_ERROR_PERMISSION &&
          api->ReadPane(0, 0, page) == PULSE_ERROR_PERMISSION, "current directory access does not grant workspace access");
    f.manifest.resources.push_back("files.readDirectory");
    f.other.view.loading = true;
    Check(api->ReadTab(0, tab) == PULSE_OK && tab.panes.size() == 2 && tab.panes[0].focused &&
          tab.panes[0].directory == json::Utf8(f.pane.view.current_path) && tab.panes[1].loading &&
          tab.panes[1].directory.empty(), "workspace exposes only loaded directory paths");
    Check(api->ReadTab(1, tab) == PULSE_ERROR_ARGUMENT && !tab.tab_count &&
          api->ReadPane(0, 2, page) == PULSE_ERROR_ARGUMENT, "bad slot clears stale output");
    f.other.view.current_path = L"C:\\other";
    f.other.view.loading = false;
    f.other.view.SetSnapshot(f.pane.view.snapshot);
    f.other.view.SelectOnly(0);
    Check(f.client.ViewRead(focused) == PULSE_OK && api->ReadPane(0, 1, page, 0, 0, 1) == PULSE_OK &&
          page.items.size() == 1 && page.items.front().Selected() && page.revision != focused.revision,
          "independent cross-pane selection snapshot");
    const auto token = page.revision;
    Check(f.client.SelectionApply(token, {}) == PULSE_ERROR_STATE &&
          api->ReadPane(0, 0, page, token, 1) == PULSE_ERROR_STATE &&
          api->ReadPane(0, 1, page, token, 1) == PULSE_OK && f.pane.view.IsSelected(3),
          "read-only token cannot address the focused pane or another slot");
    f.other.view.ClearSelection();
    Check(api->ReadPane(0, 1, page, token, 1) == PULSE_ERROR_STATE, "stale pane rejected");
    const auto rev = focused.revision;
    Check(api->SetFilter(rev, std::string_view("a\0b", 3)) == PULSE_ERROR_ARGUMENT &&
          api->SetFilter(rev, std::string(512, 'a')) == PULSE_ERROR_ARGUMENT &&
          api->SetFilter(rev, "\xff") == PULSE_ERROR_ARGUMENT &&
          api->SetGroup(rev, PULSE_ACTION_GROUP_COLUMN) == PULSE_ERROR_ARGUMENT &&
          api->SetGroup(rev, PULSE_ACTION_GROUP_TYPE, "id") == PULSE_ERROR_ARGUMENT, "invalid rules rejected");
    Check(api->SetFilter(rev, ".txt") == PULSE_OK && api->SetFilter(rev, "") == PULSE_ERROR_STATE &&
          f.client.ViewRead(focused) == PULSE_OK && focused.total == 2 && focused.filter == ".txt",
          "filter consumes focused revision and preserves hidden-file rules");
    ui::PaneViewModel model;
    model.extension_columns.resize(2);
    model.extension_columns[1].key = L"view-test/category";
    Check(ResolveActionGroup(model, PULSE_ACTION_GROUP_COLUMN, "view-test", L"category") == app::GroupBy::Extension1 &&
          !ResolveActionGroup(model, PULSE_ACTION_GROUP_COLUMN, "unrelated", L"category") &&
          ResolveActionGroup(model, PULSE_ACTION_GROUP_TAG, "", {}) == app::GroupBy::Tag,
          "group by an owned visible column or a built-in rule");
    f.legacy = true;
    Check(!sdk::WorkspaceClient::TryQuery(f.Host()), "unavailable on V1");
}

void PagesAndSelection() {
    Fixture f;
    auto& tab = f.pane.view;
    tab.sort_column = ui::SortColumn::Mtime;
    tab.sort_direction = ui::SortDirection::Desc;
    tab.filter_text = L".txt";
    sdk::ActionViewPage page;
    auto& client = f.client;
    Check(client.ViewRead(page, 0, 0, 1) == PULSE_OK && page.revision && page.total == 2 &&
          page.HasMore() && page.NextOffset() == 1 && page.items[0].name == "alpha.txt" &&
          page.directory == json::Utf8(tab.current_path) && page.filter == ".txt" &&
          page.sort_column == PULSE_ACTION_SORT_MODIFIED && page.descending &&
          page.view_mode == PULSE_ACTION_VIEW_DETAILS, "paged real filter, hidden rows, sort and UNC directory");
    const auto first = page;
    const uint64_t id = page.revision;
    Check(client.ViewRead(page, id, page.NextOffset()) == PULSE_OK && page.offset == 1 &&
          !page.HasMore() && page.items.size() == 1 && page.items[0].name == "照片.txt" &&
          page.items[0].size_bytes == 0x100000002ull && page.items[0].modified_filetime == 0x100000002ull &&
          page.items[0].created_filetime == 3 && page.items[0].accessed_filetime == 4 &&
          page.items[0].attributes == FILE_ATTRIBUTE_READONLY && page.items[0].Selected() &&
          page.items[0].Focused() && first.items[0].name == "alpha.txt", "owned UTF-8 and 64-bit snapshot metadata");
    Check(client.ViewRead(page, id, 2) == PULSE_OK && page.items.empty() && !page.HasMore() &&
          client.ViewRead(page, id, 3) == PULSE_ERROR_ARGUMENT && !page.revision, "end and out-of-range pages");
    const auto before = tab.selection_revision;
    Check(client.ViewReveal(id, 1) == PULSE_OK && f.revealed == 3 && tab.selection_revision == before &&
          client.ViewReveal(id, 2) == PULSE_ERROR_ARGUMENT, "reveal resolves source index without changing selection");
    Check(client.SelectionApply(id, std::array{0u, 2u}) == PULSE_ERROR_ARGUMENT &&
          client.SelectionApply(id, std::array{0u, 0u}) == PULSE_ERROR_ARGUMENT &&
          client.SelectionApply(id, {}, PULSE_ACTION_SELECT_TOGGLE) == PULSE_ERROR_ARGUMENT &&
          client.SelectionApply(id, std::array{0u}, 4) == PULSE_ERROR_ARGUMENT &&
          client.SelectionApply(id, std::vector<uint32_t>(4097)) == PULSE_ERROR_ARGUMENT &&
          tab.selection_revision == before && tab.IsSelected(3), "invalid batches never partially apply");
    const std::array one{0u};
    Check(client.SelectionApply(id, one) == PULSE_OK && tab.SelectedIndices() == std::vector{0} &&
          client.SelectionApply(id, {}) == PULSE_ERROR_STATE, "replace and reject replay");
    Check(client.ViewRead(page) == PULSE_OK &&
          client.SelectionApply(page.revision, std::array{0u, 1u}, PULSE_ACTION_SELECT_ADD) == PULSE_OK &&
          tab.SelectedIndices() == std::vector{0, 3}, "add is idempotent and skips filtered rows");
    Check(client.ViewRead(page) == PULSE_OK &&
          client.SelectionApply(page.revision, one, PULSE_ACTION_SELECT_REMOVE) == PULSE_OK &&
          tab.SelectedIndices() == std::vector{3}, "remove preserves unrelated selection");
    Check(client.ViewRead(page) == PULSE_OK &&
          client.SelectionApply(page.revision, std::array{0u, 1u}, PULSE_ACTION_SELECT_TOGGLE) == PULSE_OK &&
          tab.SelectedIndices() == std::vector{0}, "toggle adds and removes in one batch");
    Check(client.ViewRead(page) == PULSE_OK && client.SelectionApply(page.revision, {}) == PULSE_OK &&
          tab.SelectedCount() == 0, "explicit empty replacement clears selection");
    tab.filter_text.clear();
    Check(client.ViewRead(page) == PULSE_OK && page.items.size() == 4 &&
          page.items.back().Directory() && page.items.back().Reparse(), "directory and reparse flags");
    tab.filter_text = L"no-matches";
    Check(client.ViewRead(page) == PULSE_OK && page.total == 0 && page.items.empty() && page.revision,
          "empty filtered view still delivers a revision");
}

void DetailsTree() {
    Fixture f;
    auto& tab = f.pane.view;
    tab.tree = std::make_shared<app::DetailsTree>();
    auto& tree = *tab.tree;
    tree.base = tree.combined = tab.snapshot;
    tree.base_size = tab.snapshot->size();
    tree.built_revision = tree.revision;
    tree.map = std::make_shared<const std::vector<int>>(std::initializer_list<int>{0, 2, 3, 4});
    tree.rows = std::make_shared<ui::DetailsTreeRows>();
    sdk::ActionViewPage page;
    Check(f.client.ViewRead(page) == PULSE_OK && page.total == 4 &&
          f.client.SelectionApply(page.revision, std::array{1u}) == PULSE_OK &&
          tab.SelectedIndices() == std::vector{2}, "flat Details tree uses the directory row map");
    ++tree.revision;
    Check(f.client.ViewRead(page) == PULSE_ERROR_STATE, "unsettled tree revision is unavailable");
    tree.built_revision = tree.revision;
    auto expanded = std::make_shared<std::vector<fs::DirEntry>>(*tab.snapshot);
    expanded->emplace_back().name = L"nested.txt";
    tree.combined = expanded;
    Check(f.client.ViewRead(page) == PULSE_ERROR_UNAVAILABLE, "expanded subfolder rows do not escape current directory");
    tree.combined = tab.snapshot;
    auto api = sdk::WorkspaceClient::TryQuery(f.Host());
    Check(api && f.client.ViewRead(page) == PULSE_OK && api->SetFilter(page.revision, ".txt") == PULSE_OK &&
          f.client.ViewRead(page) == PULSE_OK && page.total == 2 && page.filter == ".txt" &&
          api->SetFilter(page.revision, {}) == PULSE_OK && f.client.ViewRead(page) == PULSE_OK && page.total == 4,
          "flat Details filter and clear are readable before the next frame");
}

void StaleAndFiltered() {
    Fixture f;
    auto& tab = f.pane.view;
    auto& client = f.client;
    sdk::ActionViewPage page;
    const auto stale = [&](auto change, const char* label) {
        const auto status = client.ViewRead(page);
        const auto revision = page.revision;
        change();
        const auto old = tab.selection_revision;
        Check(status == PULSE_OK && client.SelectionApply(revision, {}) == PULSE_ERROR_STATE &&
              client.ViewRead(page, revision, 1) == PULSE_ERROR_STATE &&
              tab.selection_revision == old, label);
    };
    stale([&] { tab.SelectOnly(2); }, "user selection invalidates deferred result");
    stale([&] { tab.filter_text = L"txt"; }, "filter change invalidates result");
    stale([&] { tab.sort_direction = ui::SortDirection::Desc; }, "sort change invalidates result");
    stale([&] { tab.SetSnapshot(std::make_shared<const std::vector<fs::DirEntry>>(*tab.snapshot)); },
          "same folder replacement snapshot invalidates result");
    app::Pane other;
    other.view.current_path = tab.current_path;
    other.view.SetSnapshot(tab.snapshot);
    stale([&] { f.focused = &other; }, "switch to pane sharing the same directory snapshot");
    f.focused = &f.pane;
    stale([&] { tab.loading = true; }, "loading suppresses reads and writes");
    tab.loading = false;
    tab.filter_text.clear();
    tab.compare_diff_only = true;
    tab.compare_marks = std::make_shared<const std::vector<uint8_t>>(std::initializer_list<uint8_t>{0,1,1,0,1});
    Check(client.ViewRead(page) == PULSE_OK && page.items.size() == 2 && page.items[0].name == "gamma.dat" &&
          client.ViewReveal(page.revision, 1) == PULSE_OK && f.revealed == 4, "compare-only mapping respects hidden rows");
    stale([&] { tab.compare_diff_only = false; }, "comparison map invalidation");
    tab.compare_marks.reset();
    tab.group_by = static_cast<int>(app::GroupBy::Name);
    ui::PaneViewModel model;
    app::FillPaneViewModel(model, f.pane);
    const auto* groups = model.Groups();
    Check(groups && groups->size() >= 2, "real grouped view fixture");
    if (groups && groups->size() >= 2) {
        const auto first = groups->front();
        stale([&] { tab.collapsed_groups[tab.current_path].insert(first.key); ++tab.group_collapse_rev; },
              "group collapse invalidates existing positions");
        Check(client.ViewRead(page) == PULSE_OK && page.total == model.EntryCount() - first.count &&
              client.ViewReveal(page.revision, 0) == PULSE_OK && f.revealed == model.SourceIndex(first.count),
              "collapsed rows are excluded from paging and reveal");
    }
    stale([&] { tab.current_path = L"pulse:this-pc"; }, "navigation to a virtual view expires an in-flight scan");
    Check(client.ViewRead(page) == PULSE_ERROR_UNAVAILABLE, "virtual view unavailable");
}

void Contract() {
    Fixture f;
    PulseActionsV2 api{};
    Check(f.adapter.Query(2, &api, sizeof(PulseActionsV1)) == PULSE_ERROR_ARGUMENT &&
          f.adapter.Query(3, &api, sizeof(api)) == PULSE_ERROR_ARGUMENT &&
          f.adapter.Query(4, &api, sizeof(api)) == PULSE_ERROR_ABI &&
          f.adapter.Query(2, &api, sizeof(api)) == PULSE_OK && api.version == 2 && api.size == sizeof(api) &&
          api.nav_back(api.context) == PULSE_OK, "V2 size negotiation and V1 prefix");
    sdk::ActionViewPage page;
    f.legacy = true;
    const auto legacy = sdk::ActionsClient::TryQuery(f.Host());
    Check(legacy && legacy->ViewRead(page) == PULSE_ERROR_UNAVAILABLE && legacy->NavBack() == PULSE_OK,
          "V1 host graceful degradation");
    f.legacy = false;
    f.manifest.resources = {"context.read"};
    Check(f.client.ViewRead(page) == PULSE_ERROR_PERMISSION, "directory read declaration required");
    f.manifest.resources = {"files.readCurrentDirectory"};
    Check(f.client.ViewRead(page) == PULSE_ERROR_PERMISSION, "context declaration required");
    f.manifest.resources.push_back("context.read");
    Check(f.client.ViewRead(page, 0, 1) == PULSE_ERROR_ARGUMENT &&
          f.client.ViewRead(page, 0, 0, 0) == PULSE_ERROR_ARGUMENT &&
          f.client.ViewRead(page, 0, 0, 257) == PULSE_ERROR_ARGUMENT &&
          api.view_read(api.context, 0, 0, 1, nullptr, nullptr) == PULSE_ERROR_ARGUMENT,
          "invalid page requests rejected");
    struct Nested { PulseActionsV2* api; PulseStatus status; } nested{&api, PULSE_OK};
    Check(api.view_read(api.context, 0, 0, 1, [](void* user, const PulseActionViewPage* p) {
        auto& n = *static_cast<Nested*>(user);
        n.status = n.api->selection_apply(n.api->context, p->revision, 0, nullptr, 0);
    }, &nested) == PULSE_OK && nested.status == PULSE_ERROR_STATE, "no recursive selection during callback");
    Check(api.view_read(api.context, 0, 0, 1, [](void*, const PulseActionViewPage*) { throw 1; }, nullptr)
          == PULSE_ERROR_STATE && f.client.ViewRead(page) == PULSE_OK, "throwing callback contained and guard released");
    const auto old = page.revision;
    Fixture other;
    sdk::ActionViewPage foreign;
    Check(other.client.ViewRead(foreign) == PULSE_OK && other.client.SelectionApply(old, {}) == PULSE_ERROR_STATE &&
          f.client.ViewRead(page) == PULSE_OK && f.client.ViewReveal(old, 0) == PULSE_ERROR_STATE,
          "foreign and superseded revisions rejected");
    Check(f.client.NavBack() == PULSE_OK && f.client.ViewReveal(page.revision, 0) == PULSE_ERROR_STATE &&
          f.client.ViewRead(page) == PULSE_OK, "navigation invalidates the token even before the next snapshot lands");
    PulseStatus worker = PULSE_OK;
    std::thread([&] { worker = api.view_reveal(api.context, page.revision, 0); }).join();
    Check(worker == PULSE_ERROR_STATE, "owner thread enforced");
    f.manifest.resources.clear();
    Check(f.client.SelectionApply(page.revision, {}) == PULSE_ERROR_PERMISSION &&
          f.client.ViewReveal(page.revision, 0) == PULSE_ERROR_PERMISSION, "resources checked on writes and reveal");
    f.live = false;
    Check(f.client.ViewRead(page) == PULSE_ERROR_STATE, "stale caller rejected");
    f.live = true;
    f.manifest.resources = {"context.read", "files.readCurrentDirectory"};
    bool active = false;
    struct Closing { ActionsAdapter* adapter; bool* active; } closing{&f.adapter, &active};
    Check(api.view_read(api.context, 0, 0, 1, [](void* user, const PulseActionViewPage*) {
        auto& c = *static_cast<Closing*>(user);
        c.adapter->Close();
        *c.active = c.adapter->CallbackActive();
    }, &closing) == PULSE_OK && active && !f.adapter.CallbackActive(), "stop waits for an in-flight view callback");
    Check(f.client.ViewRead(page) == PULSE_ERROR_STATE && f.adapter.Query(2, &api, sizeof(api)) == PULSE_ERROR_STATE,
          "closed attachment rejects old table and query");
}
}

int main() {
    Workspace();
    PagesAndSelection();
    DetailsTree();
    StaleAndFiltered();
    Contract();
    std::printf("actions_view_test: %d failed\n", failures);
    return failures ? 1 : 0;
}
