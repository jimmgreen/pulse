#include <pulse/folder_compare.hpp>
#include <array>
#include <cstdio>
#include <string_view>

namespace {
using namespace pulse::sdk;
int failures = 0;
void Check(bool value, const char* label) {
    std::printf("[%s] %s\n", value ? "PASS" : "FAIL", label);
    if (!value) ++failures;
}

struct Item {
    std::string name;
    uint64_t size = 1, time = 1;
    uint32_t flags = 0;
};

// Two independent attachment cursors. The focused pane is on the right,
// in tab 1. Applying a cross-pane revision or a peer row fails this fixture.
struct Fixture {
    uint32_t version = 4, focus = 1, pane_count = 2;
    bool active = true, loading = false, ordinary = true, deny = false;
    bool malformed = false, wrong_directory = false, wrong_focus = false;
    bool filtered = false, descending = false;
    std::vector<Item> left, right;
    uint64_t view = 10, peer = 100;
    uint32_t starts = 0, applies = 0, view_checks = 0, peer_checks = 0;
    PulseStatus apply_result = PULSE_OK;
    std::vector<uint32_t> selected;

    Host GetHost() { return Host({sizeof(PulseHostV1), PULSE_ABI_VERSION_1, this, Query}); }
    static PulseStatus PULSE_CALL Query(void* context, PulseStringView name, uint32_t v, void* out, uint32_t size) {
        if (std::string_view(name.data, name.length) != PULSE_ACTIONS_INTERFACE ||
            v > static_cast<Fixture*>(context)->version) return PULSE_ERROR_ABI;
        if (v == 1 && size == sizeof(PulseActionsV1)) {
            auto& api = *static_cast<PulseActionsV1*>(out);
            api.size = size;
            api.version = v;
            api.context = context;
            api.tab_query_state = [](void*, PulseTabState* state) -> PulseStatus {
                if (state->size != sizeof(*state)) return PULSE_ERROR_ABI;
                state->active_index = 1;
                state->count = 2;
                return PULSE_OK;
            };
        } else if (v == 2 && size == sizeof(PulseActionsV2)) {
            auto& api = *static_cast<PulseActionsV2*>(out);
            api.size = size;
            api.version = v;
            api.context = context;
            api.view_read = [](void* ctx, uint64_t rev, uint32_t offset, uint32_t limit,
                               PulseActionViewFn fn, void* user) {
                return static_cast<Fixture*>(ctx)->Read(true, rev, offset, limit, fn, user);
            };
            api.view_reveal = [](void*, uint64_t, uint32_t) -> PulseStatus { return PULSE_ERROR_STATE; };
            api.selection_apply = [](void* ctx, uint64_t rev, uint32_t mode, const uint32_t* rows,
                                     uint32_t count) -> PulseStatus {
                auto& f = *static_cast<Fixture*>(ctx);
                ++f.applies;
                if (rev != f.view || mode != PULSE_ACTION_SELECT_REPLACE || !count ||
                    count > PULSE_ACTION_SELECTION_LIMIT) return PULSE_ERROR_ARGUMENT;
                if (f.apply_result != PULSE_OK) return f.apply_result;
                try { f.selected.assign(rows, rows + count); } catch (...) { return PULSE_ERROR_STATE; }
                ++f.view;
                return PULSE_OK;
            };
        } else if (v == 3 && size == sizeof(PulseActionsV3)) {
            SetWorkspace(*static_cast<PulseActionsV3*>(out), context, v);
        } else if (v == 4 && size == sizeof(PulseActionsV4)) {
            auto& api = *static_cast<PulseActionsV4*>(out);
            SetWorkspace(api, context, v);
            api.workspace_subscribe = [](void*, uint32_t, PulseWorkspaceChangeFn, void*,
                                         PulseWorkspaceSubscriptionId*) -> PulseStatus { return PULSE_ERROR_STATE; };
            api.workspace_unsubscribe = [](void*, PulseWorkspaceSubscriptionId) -> PulseStatus { return PULSE_ERROR_STATE; };
        } else return PULSE_ERROR_ABI;
        return PULSE_OK;
    }

    template<class Api>
    static void SetWorkspace(Api& api, void* context, uint32_t version_number) {
        api.size = sizeof(api);
        api.version = version_number;
        api.context = context;
        api.view_set_filter = [](void*, uint64_t, PulseStringView) -> PulseStatus { return PULSE_ERROR_STATE; };
        api.view_set_group = [](void*, uint64_t, uint32_t, PulseStringView) -> PulseStatus { return PULSE_ERROR_STATE; };
        api.workspace_read = [](void* ctx, uint32_t tab, PulseActionWorkspaceFn fn, void* user) -> PulseStatus {
            auto& f = *static_cast<Fixture*>(ctx);
            if (tab != 1) return PULSE_ERROR_ARGUMENT;
            PulseActionPane panes[] = {{sizeof(PulseActionPane), PULSE_ACTION_PANE_DIRECTORY, View("D:\\left")},
                                       {sizeof(PulseActionPane), PULSE_ACTION_PANE_DIRECTORY, View("D:\\right")}};
            if (!f.ordinary) panes[0].flags = 0;
            if (f.loading) panes[0].flags |= PULSE_ACTION_PANE_LOADING;
            panes[f.focus].flags |= PULSE_ACTION_PANE_FOCUSED;
            if (f.wrong_focus) panes[1 - f.focus].flags |= PULSE_ACTION_PANE_FOCUSED;
            PulseActionWorkspace info{};
            info.size = sizeof(info);
            info.tab = tab;
            info.tab_count = 2;
            info.active = f.active;
            info.count = f.pane_count;
            info.panes = panes;
            fn(user, &info);
            return PULSE_OK;
        };
        api.pane_read = [](void* ctx, uint32_t tab, uint32_t pane, uint64_t rev, uint32_t offset,
                           uint32_t limit, PulseActionViewFn fn, void* user) -> PulseStatus {
            auto& f = *static_cast<Fixture*>(ctx);
            if (tab != 1 || pane != 1 - f.focus) return PULSE_ERROR_ARGUMENT;
            return f.Read(false, rev, offset, limit, fn, user);
        };
    }

    PulseStatus Read(bool current, uint64_t rev, uint32_t offset, uint32_t limit, PulseActionViewFn fn, void* user) {
        if (deny) return PULSE_ERROR_PERMISSION;
        const bool is_right = current == (focus == 1);
        const auto& items = is_right ? right : left;
        auto& token = current ? view : peer;
        if (!limit || limit > PULSE_ACTION_PAGE_LIMIT || offset > items.size() || (!rev && offset))
            return PULSE_ERROR_ARGUMENT;
        if (!rev) { ++token; ++starts; }
        else if (rev != token) return PULSE_ERROR_STATE;
        if (rev && offset == items.size()) ++(current ? view_checks : peer_checks);
        PulseActionViewPage page{};
        page.size = sizeof(page);
        page.offset = offset;
        page.total = static_cast<uint32_t>(items.size());
        if (current) page.descending = descending;
        else if (filtered) page.filter = View("*.txt");
        page.directory = View(wrong_directory ? "D:\\wrong" : is_right ? "D:\\right" : "D:\\left");
        page.revision = token;
        std::array<PulseActionViewItem, PULSE_ACTION_PAGE_LIMIT> buffer{};
        while (!malformed && page.count < limit && offset + page.count < items.size()) {
            const auto& item = items[offset + page.count];
            auto& output = buffer[page.count++];
            output.size = sizeof(output);
            output.name = View(item.name);
            output.flags = item.flags;
            output.size_bytes = item.size;
            output.modified_filetime = item.time;
        }
        page.items = buffer.data();
        fn(user, &page);
        return PULSE_OK;
    }
};

PulseStatus Finish(FolderCompare& scan, uint32_t limit = PULSE_ACTION_PAGE_LIMIT) {
    while (!scan.Ready()) {
        const auto previous = scan.Scanned();
        const auto status = scan.Step(limit);
        if (status != PULSE_OK) return status;
        if (scan.Scanned() <= previous || scan.Scanned() - previous > limit) return PULSE_ERROR_STATE;
    }
    return PULSE_OK;
}

void Comparison() {
    Fixture f;
    f.version = 3;
    f.left = {{"remote"}, {"same"}, {"older", 7, 4}, {"newer", 3, 6}, {"size", 4}, {"kind"}, {"unknown", 1, 0}};
    f.right = {{"local"}, {"SAME"}, {"size", 3}, {"newer", 7, 9}, {"older", 4, 2},
               {"kind", 1, 1, PULSE_ACTION_ITEM_DIRECTORY}, {"unknown"}};
    FolderCompare scan;
    Check(scan.Begin(f.GetHost()) == PULSE_OK && scan.Total() == 14 && f.starts == 2 &&
          scan.Step(2) == PULSE_OK && scan.Scanned() == 2 && scan.Rows().empty() &&
          scan.SelectDifferences() == PULSE_ERROR_STATE, "V3 captures both cursors and hides partial rows");
    Check(Finish(scan, 2) == PULSE_OK && scan.Scanned() == 14 && f.starts == 2, "bounded slices reuse both revisions");
    using D = FolderDifference;
    const auto rows = scan.Rows();
    Check(rows.size() == 8 && rows[0].difference == D::OtherOnly && !rows[0].focused &&
          rows[1].difference == D::Same && rows[1].focused && rows[1].focused->item.name == "SAME" &&
          rows[2].difference == D::OtherNewer && rows[3].difference == D::FocusedNewer &&
          rows[4].difference == D::Different && rows[5].difference == D::Different &&
          rows[6].difference == D::Different && rows[7].difference == D::FocusedOnly && !rows[7].other,
          "name pairing, timestamp direction, size, type and unknown time");
    const auto a = f.view_checks, b = f.peer_checks;
    Check(scan.SelectionCount() == 6 && scan.SelectDifferences() == PULSE_OK && f.applies == 1 &&
          f.view_checks == a + 1 && f.peer_checks == b + 1 && f.selected == std::vector<uint32_t>{0, 2, 3, 4, 5, 6} &&
          scan.SelectDifferences() == PULSE_ERROR_STATE, "revalidate both and apply one focused batch once");
}

void RejectUnsafe() {
    FolderCompare scan;
    Fixture f;
    for (uint32_t v : {1u, 2u}) {
        f.version = v;
        Check(scan.Begin(f.GetHost()) == PULSE_ERROR_UNAVAILABLE && !f.starts, "legacy host has no workspace fallback");
    }
    f.version = 4;
    f.pane_count = 1;
    Check(scan.Begin(f.GetHost()) == PULSE_ERROR_UNAVAILABLE, "single pane");
    f.pane_count = 2;
    f.ordinary = false;
    Check(scan.Begin(f.GetHost()) == PULSE_ERROR_UNAVAILABLE, "virtual peer");
    f.ordinary = true;
    f.loading = true;
    Check(scan.Begin(f.GetHost()) == PULSE_ERROR_STATE, "loading peer");
    f.loading = false;
    f.wrong_focus = true;
    Check(scan.Begin(f.GetHost()) == PULSE_ERROR_STATE, "ambiguous focus");
    f.wrong_focus = false;
    f.deny = true;
    Check(scan.Begin(f.GetHost()) == PULSE_ERROR_PERMISSION, "resource denial");
    f.deny = false;
    Check(scan.Begin(f.GetHost()) == PULSE_OK && scan.Ready() && scan.Rows().empty() &&
          scan.SelectDifferences() == PULSE_OK && !f.applies, "two empty directories preserve selection");
    f.left = {{"x"}};
    Check(scan.Begin(f.GetHost()) == PULSE_OK && Finish(scan) == PULSE_OK && !scan.SelectionCount() &&
          scan.SelectDifferences() == PULSE_OK && !f.applies, "peer-only differences preserve selection");
    f.right = {{"y"}, {"z"}};
    Check(scan.Begin(f.GetHost()) == PULSE_OK && scan.Step(1) == PULSE_OK, "start cancellation test");
    scan.Cancel();
    Check(scan.Step() == PULSE_ERROR_STATE && scan.SelectDifferences() == PULSE_ERROR_STATE &&
          !scan.Total() && !f.applies, "cancel discards partial scan");
    Check(scan.Begin(f.GetHost()) == PULSE_OK && scan.Step(0) == PULSE_ERROR_ARGUMENT &&
          scan.Begin(f.GetHost()) == PULSE_OK && scan.Step(257) == PULSE_ERROR_ARGUMENT, "invalid page budgets");
    constexpr std::array reasons{"expired peer", "expired focus", "focus swap", "inactive tab", "wrong directory",
                                 "changed total", "loading peer at apply", "host rejects selection", "peer filter",
                                 "focused sort order"};
    for (size_t scenario = 0; scenario < reasons.size(); ++scenario) {
        Fixture g;
        g.left = {{"left"}};
        g.right = {{"right"}};
        Check(scan.Begin(g.GetHost()) == PULSE_OK && Finish(scan) == PULSE_OK, "prepare V4 selection");
        switch (scenario) {
        case 0: ++g.peer; break;
        case 1: ++g.view; break;
        case 2: g.focus = 0; break;
        case 3: g.active = false; break;
        case 4: g.wrong_directory = true; break;
        case 5: g.left.push_back({"added"}); break;
        case 6: g.loading = true; break;
        case 7: g.apply_result = PULSE_ERROR_STATE; break;
        case 8: g.filtered = true; break;
        case 9: g.descending = true; break;
        }
        Check(scan.SelectDifferences() == PULSE_ERROR_STATE && !scan.Ready() && g.selected.empty() &&
              g.applies == (scenario == 7 ? 1u : 0u) && scan.SelectDifferences() == PULSE_ERROR_STATE,
              reasons[scenario]);
    }
    Check(scan.Begin(f.GetHost()) == PULSE_OK, "capture focused revision before peer scan");
    ++f.view;
    Check(scan.Step(1) == PULSE_ERROR_STATE && scan.Rows().empty(), "inactive cursor expired mid-scan");
    Check(scan.Begin(f.GetHost()) == PULSE_OK && scan.Step(1) == PULSE_OK, "finish peer page");
    ++f.peer;
    Check(scan.Step() == PULSE_ERROR_STATE && !scan.Ready(), "peer changed while paging focused pane");
    f.malformed = true;
    Check(scan.Begin(f.GetHost()) == PULSE_ERROR_STATE, "truncated page cannot loop");
    f.malformed = false;
    f.left = {{"Ä.txt"}, {"ä.TXT"}};
    Check(scan.Begin(f.GetHost()) == PULSE_OK && Finish(scan, 1) == PULSE_ERROR_STATE, "Unicode duplicate across peer pages");
    f.left = {{"X"}};
    f.right = {{"x"}, {"X"}};
    Check(scan.Begin(f.GetHost()) == PULSE_OK && Finish(scan, 1) == PULSE_ERROR_STATE &&
          scan.SelectDifferences() == PULSE_ERROR_STATE && !f.applies, "duplicate focused match blocks selection");
    f.right = {{std::string("a\0b", 3)}};
    Check(scan.Begin(f.GetHost()) == PULSE_OK && Finish(scan) == PULSE_ERROR_STATE, "reject embedded NUL");
    f.right = {{"\xff"}};
    Check(scan.Begin(f.GetHost()) == PULSE_OK && Finish(scan) == PULSE_ERROR_STATE, "reject invalid UTF-8");
}

void Limits() {
    Fixture f;
    f.focus = 0;
    FolderCompare scan;
    for (uint32_t i = 0; i < PULSE_ACTION_SELECTION_LIMIT; ++i) f.left.push_back({std::to_string(i)});
    Check(scan.Begin(f.GetHost()) == PULSE_OK && Finish(scan) == PULSE_OK && scan.SelectionCount() == 4096 &&
          scan.SelectDifferences() == PULSE_OK && f.applies == 1 && f.selected.size() == 4096 &&
          f.selected.front() == 0 && f.selected.back() == 4095, "left focus, 16 pages, exact selection limit");
    f.left.push_back({"overflow"});
    Check(scan.Begin(f.GetHost()) == PULSE_OK && Finish(scan) == PULSE_OK && scan.SelectionCount() == 4097 &&
          scan.SelectDifferences() == PULSE_ERROR_UNAVAILABLE && f.applies == 1, "never truncate or split a large batch");
    f.right.reserve(FolderCompare::MaxRowsPerPane + 1);
    for (uint32_t i = 0; i < FolderCompare::MaxRowsPerPane; ++i) f.right.push_back({std::to_string(i)});
    Check(scan.Begin(f.GetHost()) == PULSE_OK && Finish(scan) == PULSE_OK &&
          scan.Rows().size() == FolderCompare::MaxRowsPerPane + 1 && scan.SelectionCount() == 1 &&
          scan.SelectDifferences() == PULSE_OK && f.selected == std::vector<uint32_t>{4096},
          "full peer at scan cap, only one focused difference");
    f.right.push_back({"one too many"});
    Check(scan.Begin(f.GetHost()) == PULSE_ERROR_UNAVAILABLE && !scan.Ready() && !scan.Total(),
          "excessive pane refused before scanning");
}
} // namespace

int main() {
    Comparison();
    RejectUnsafe();
    Limits();
    std::printf("folder_compare: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
