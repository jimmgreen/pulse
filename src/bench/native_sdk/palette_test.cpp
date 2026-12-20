#include "../../app/extensions/native/palette_adapter.h"
#include <pulse/palette.hpp>
#include <cstdio>
#include <thread>

using namespace pulse::sdk;
using pulse::extensions::native::PaletteAdapter;
int main() {
    unsigned failures = 0;
    auto check = [&](bool ok, const char* why) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", why);
        if (!ok) ++failures;
    };
    using pulse::extensions::native::PaletteFileAccess;
    constexpr PaletteFileAccess none{}, all{true, true, true, true, true};
    check(none.Missing("select.all").empty() && none.Missing("view.mode").empty(), "view-only choices remain usable");
    check(none.Missing("file.rename") == "files.readCurrentDirectory" &&
          PaletteFileAccess{true}.Missing("file.batch_rename") == "files.renameCurrentDirectory",
          "rename needs current directory and rename declarations");
    check(none.Missing("file.recycle") == "files.deleteCurrentSelection", "recycle declaration");
    check(none.Missing("nav.open") == "files.open" && none.Missing("toolbar.open_with") == "files.open",
          "open declaration");
    for (const char* id : {"file.copy", "file.cut", "file.copy_to", "file.move_to", "file.group_into_folder",
                           "file.dissolve", "file.organize"})
        check(none.Missing(id) == "files.transferCurrentSelection" && all.Missing(id).empty(), id);
    check(all.Missing("file.recycle").empty() && all.Missing("file.rename").empty() &&
          all.Missing("toolbar.open_with").empty(), "specific grants allow normal host checks");
    bool live = true, grant = true, consent = false, mutate = false;
    int ran = 0;
    PaletteAdapter::Snapshot state;
    PaletteAdapter::Row row;
    row.index = 17; row.id = "view.mode"; row.title = "视图"; row.flags = PULSE_PALETTE_ENABLED;
    state.rows.push_back(row);
    PaletteAdapter adapter({
        [&](bool invoke) -> PulseStatus { return !live ? PULSE_ERROR_STATE :
            (invoke && !grant ? PULSE_ERROR_PERMISSION : PULSE_OK); },
        [&] { return state; },
        [&](const auto&) { if (mutate) state.selection++; return consent; },
        [&](const auto& item) { ++ran; return item.index == 17; }
    });
    struct { PulsePaletteV1 api{}; uint64_t canary = 47; } output;
    auto& api = output.api;
    check(adapter.Query(2, &api, sizeof(api)) == PULSE_ERROR_ABI, "unknown version rejected");
    check(adapter.Query(1, &api, sizeof(api)-1) == PULSE_ERROR_ABI, "truncated caller rejected");
    check(adapter.Query(1, &api, sizeof(output)) == PULSE_OK && output.canary == 47 &&
          api.version == 1 && api.size == sizeof(api), "size clamp and canary");
    PaletteClient client(api);
    std::vector<PaletteItem> rows;
    auto list = [&] { return client.List(rows) == PULSE_OK && !rows.empty(); };
    check(list() && rows[0].title == "视图", "owned UTF-8 copy");
    auto old = rows.at(0);
    check(list() && client.Invoke(old) == PULSE_ERROR_STATE, "stale token rejected");
    check(client.Invoke(rows.at(0)) == PULSE_OK && ran == 1 && client.Invoke(rows.at(0)) == PULSE_ERROR_STATE,
          "dispatch exactly once");
    grant = false;
    check(client.Run("view.mode") == PULSE_ERROR_PERMISSION, "operations.own required");
    grant = true;
    check(list(), "list before view change");
    ++state.view_generation;
    check(client.Invoke(rows[0]) == PULSE_ERROR_STATE, "changed view rejected");
    check(list(), "list before pending navigation");
    ++state.pending;
    check(client.Invoke(rows[0]) == PULSE_ERROR_STATE, "pending navigation invalidates action");
    check(list(), "list before directory load");
    state.loading = true;
    check(client.Invoke(rows[0]) == PULSE_ERROR_STATE, "loading transition invalidates action");
    check(list(), "list before option replacement");
    state.rows[0].command = 104;
    check(client.Invoke(rows[0]) == PULSE_ERROR_STATE, "replaced option rejected");
    state.rows[0].flags |= PULSE_PALETTE_CONFIRM;
    check(client.Run("view.mode") == PULSE_ERROR_PERMISSION && ran == 1, "cancelled confirmation");
    consent = true; mutate = true;
    check(client.Run("view.mode") == PULSE_ERROR_STATE && ran == 1, "recheck after modal message loop");
    mutate = false;
    check(client.Run("view.mode") == PULSE_OK && ran == 2, "confirmed live action");
    state.rows.push_back(row);
    check(client.Run("view.mode") == PULSE_ERROR_ARGUMENT, "duplicate alias rejected");
    state.rows.pop_back();
    state.rows[0].denied = true;
    check(client.Run("view.mode") == PULSE_ERROR_PERMISSION && ran == 2, "missing resource overrides enabled flag");
    state.rows[0].denied = false;
    state.rows[0].flags = PULSE_PALETTE_USER_ONLY;
    check(client.Run("view.mode") == PULSE_ERROR_PERMISSION, "manual action protected");
    state.rows[0].flags = 0;
    check(client.Run("view.mode") == PULSE_ERROR_UNAVAILABLE, "disabled action");
    PulseStatus status = PULSE_OK;
    std::thread thread([&] { status = client.List(rows); });
    thread.join();
    check(status == PULSE_ERROR_STATE, "worker denied");
    struct Reenter { PulsePaletteV1 api; PulseStatus nested = PULSE_OK; } nested{api};
    status = api.list(api.context, [](void* raw, const PulsePaletteItem* item) {
        auto& n = *static_cast<Reenter*>(raw);
        n.nested = n.api.invoke(n.api.context, item->token);
    }, &nested);
    check(status == PULSE_OK && nested.nested == PULSE_ERROR_STATE && !adapter.CallbackActive(), "no nested invocation");
    live = false;
    check(client.List(rows) == PULSE_ERROR_STATE && rows.empty() && ran == 2, "closed session rejected");
    return failures ? 1 : 0;
}
