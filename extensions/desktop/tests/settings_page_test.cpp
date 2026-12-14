#include "plugin/settings_page.h"
#include "../../src/app/extensions/native/ui_model.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <functional>
#include <map>
#include <set>

namespace {
std::function<void(const PulseUiModelTree*)> model_capture;
PulseStringView Sv(const std::string& s) { return {s.data(), static_cast<uint32_t>(s.size())}; }
std::string Str(PulseStringView v) { return {v.data, v.length}; }
// Every tree the page hands the host, run through Pulse's own validator (what the settings host does).
std::vector<std::string> g_validator_errors;
size_t g_validated_trees = 0;
pulse::extensions::UiTree g_last_ui_tree;  // the last accepted tree (settings_render_test paints it)
void Validate(const PulseUiModelTree* tree) {
    pulse::extensions::UiTree out;
    std::set<std::string> commands;
    std::string error;
    ++g_validated_trees;
    if (pulse::extensions::native::ConvertUiModel(tree, out, commands, error) != PULSE_OK) g_validator_errors.push_back(error);
    else g_last_ui_tree = std::move(out);
}
// Canvas drawing scripts have their own option budget in the SDK (4096 bytes per entry, ui_tree.cpp).
size_t g_max_canvas_opt = 0;
void WalkNode(const PulseUiModelNode* n, size_t depth, size_t& nodes, size_t& max_depth,
              size_t& max_id, size_t& max_opt, size_t& max_text) {
    if (!n) return;
    ++nodes;
    max_depth = std::max(max_depth, depth);
    max_id = std::max<size_t>(max_id, n->id.length);
    if (n->text.present) max_text = std::max<size_t>(max_text, n->text.value.length);
    if (n->detail.present) max_text = std::max<size_t>(max_text, n->detail.value.length);
    if (n->message.present) max_text = std::max<size_t>(max_text, n->message.value.length);
    if (n->options.present && n->options.data) {
        for (uint32_t i = 0; i < n->options.count; ++i) {
            if (n->type == PULSE_UI_MODEL_CANVAS) g_max_canvas_opt = std::max<size_t>(g_max_canvas_opt, n->options.data[i].length);
            else max_opt = std::max<size_t>(max_opt, n->options.data[i].length);
        }
    }
    if (n->children.present && n->children.data) {
        for (uint32_t i = 0; i < n->children.count; ++i) {
            WalkNode(&n->children.data[i], depth + 1, nodes, max_depth, max_id, max_opt, max_text);
        }
    }
}
struct Host {
    std::set<std::string> controls;
    pulse::extensions::UiTree rendered;
    void Capture(const PulseUiModelTree* t) {
        Validate(t);
        rendered = g_last_ui_tree;
        controls.clear();
        auto visit = [&](auto&& recurse, const PulseUiModelNode& n) -> void {
            if (n.state.present) controls.insert(Str(n.state.value));
            if (n.children.present)
                for (uint32_t i = 0; i < n.children.count; ++i) recurse(recurse, n.children.data[i]);
        };
        visit(visit, *t->root);
    }
    std::map<std::string,std::string> all_states;
    std::map<std::string,std::pair<PulseUiClickFn,void*>> command_callbacks;
    unsigned saves=0;
    unsigned rejected_values=0;
    bool enforce_value_limit=false;
    bool reject_submission=false;
    bool synchronous_failure=false;
    bool synchronous_conflict=false;
    bool synchronous_load=false;
    std::vector<std::string> label_options;
    std::string ui_label;
    PulseUiStateChangedFn state = nullptr;
    void* state_user = nullptr;
    PulseResourcesCompletionFn get = nullptr, set = nullptr;
    void* get_user = nullptr;
    void* set_user = nullptr;
    std::string written, stored, inflight_value, ui_material, initial_ui_material, initial_ui_opacity;
    size_t updates = 0, update_max_nodes = 0, update_max_depth = 0, update_max_states = 0;
    size_t tree_nodes = 0, tree_max_depth = 0, tree_states = 0, tree_max_id = 0, tree_max_opt = 0, tree_max_text = 0;
    uint64_t expected_version = 0;
    uint64_t next = 1;
    static PulseStatus PULSE_CALL Query(void* context, PulseStringView name, uint32_t, void* out, uint32_t size) {
        auto* self = static_cast<Host*>(context);
        if (Str(name) == PULSE_RESOURCES_INTERFACE_NAME && size == sizeof(PulseResourcesV1)) {
            PulseResourcesV1 api{}; api.context = self;
            api.settings_get = [](void* p, PulseResourcesCompletionFn cb, void* u, uint64_t* id) -> PulseStatus {
                auto& h = *static_cast<Host*>(p); h.get = cb; h.get_user = u; *id = h.next++;
                if(h.synchronous_load){const auto saved=h.stored;h.Load(saved.c_str(),h.expected_version+1);}
                return PULSE_OK;
            };
            api.settings_set = [](void* p, PulseStringView, PulseStringView value, uint32_t, uint64_t version,
                                  PulseResourcesCompletionFn cb, void* u, uint64_t* id) -> PulseStatus {
                auto& h = *static_cast<Host*>(p); ++h.saves; h.written = Str(value);
                if (h.enforce_value_limit && value.length > 1024) {
                    ++h.rejected_values; return PULSE_ERROR_ARGUMENT;
                }
                if (h.reject_submission) return PULSE_ERROR_UNAVAILABLE;
                if (h.synchronous_failure || h.synchronous_conflict) {
                    PulseResourcesReply reply{}; reply.status=PULSE_ERROR_STATE;
                    const std::string error=h.synchronous_conflict?"version_conflict":"fixture_io_failure"; reply.error=Sv(error);
                    cb(u,&reply); return PULSE_OK;
                }
                h.set = cb; h.set_user = u;
                h.inflight_value=h.written;
                h.expected_version = version;
                *id = h.next++; return PULSE_OK;
            };
            std::memcpy(out, &api, size); return PULSE_OK;
        }
        if (Str(name) == PULSE_SETTINGS_PAGES_INTERFACE_NAME && size == sizeof(PulseSettingsPagesV1)) {
            PulseSettingsPagesV1 api{}; api.context = self;
            api.create = [](void* p, PulseStringView, const PulseUiModelTree* tree, uint64_t* id) -> PulseStatus {
                auto& h = *static_cast<Host*>(p);
                if (tree) {
                    h.Capture(tree);
                    if (model_capture) model_capture(tree);
                    h.tree_nodes = 0;
                    h.tree_max_depth = 0;
                    h.tree_states = tree->state_count;
                    h.tree_max_id = 0;
                    h.tree_max_opt = 0;
                    h.tree_max_text = 0;
                    WalkNode(tree->root, 0, h.tree_nodes, h.tree_max_depth,
                             h.tree_max_id, h.tree_max_opt, h.tree_max_text);
                    const auto collect = [&](auto&& self, const PulseUiModelNode* node) -> void {
                        if (!node) return;
                        if (Str(node->id)=="label-seg" && node->options.present)
                            for(uint32_t i=0;i<node->options.count;++i)h.label_options.push_back(Str(node->options.data[i]));
                        if(node->children.present)for(uint32_t i=0;i<node->children.count;++i)self(self,&node->children.data[i]);
                    };
                    collect(collect,tree->root);
                    for (uint32_t i = 0; i < tree->state_count; ++i) {
                        h.all_states[Str(tree->states[i].key)] = Str(tree->states[i].value);
                        if (Str(tree->states[i].key) == "material") h.initial_ui_material = Str(tree->states[i].value);
                        if (Str(tree->states[i].key) == "opacity") h.initial_ui_opacity = Str(tree->states[i].value);
                    }
                }
                *id = 1; return PULSE_OK;
            };
            api.query = [](void* p, uint64_t, PulseStringView n, uint32_t v, void* o, uint32_t s) -> PulseStatus { return Query(p, n, v, o, s); };
            api.remove = [](void*, uint64_t) -> PulseStatus { return PULSE_OK; };
            std::memcpy(out, &api, size); return PULSE_OK;
        }
        if (Str(name) == PULSE_UI_EVENTS_INTERFACE_NAME && size == sizeof(PulseUiEventsV1)) {
            PulseUiEventsV1 api{}; api.context = self;
            api.subscribe_state = [](void* p, uint64_t, PulseStringView, uint32_t, PulseUiStateChangedFn cb, void* u, uint64_t* token) -> PulseStatus {
                auto& h = *static_cast<Host*>(p); h.state = cb; h.state_user = u; *token = 1; return PULSE_OK;
            };
            std::memcpy(out, &api, size); return PULSE_OK;
        }
        if (Str(name) == PULSE_UI_MODEL_INTERFACE && size == sizeof(PulseUiModelV1)) {
            PulseUiModelV1 api{}; api.context = self;
            api.subscribe_command=[](void* p,uint64_t,PulseStringView id,PulseUiClickFn cb,void* user,uint64_t* token)->PulseStatus {
                auto& h=*static_cast<Host*>(p);h.command_callbacks[Str(id)]={cb,user};*token=h.next++;return PULSE_OK;
            };
            api.update = [](void* p, uint64_t, const PulseUiModelTree* tree) -> PulseStatus {
                auto& h = *static_cast<Host*>(p);
                if (!tree || !tree->root) return PULSE_ERROR_ARGUMENT;
                h.Capture(tree);
                size_t nodes = 0, depth = 0, id = 0, opt = 0, text = 0;
                WalkNode(tree->root, 0, nodes, depth, id, opt, text);
                // The SDK rejects it (sdk/native/include/pulse/ui_model.h: nodes 384/depth 12, states 128).
                if (nodes > 384 || depth > 12 || tree->state_count > 128 || g_max_canvas_opt > 4096) return PULSE_ERROR_ARGUMENT;
                ++h.updates;
                h.update_max_nodes = std::max(h.update_max_nodes, nodes);
                h.update_max_depth = std::max(h.update_max_depth, depth);
                h.update_max_states = std::max<size_t>(h.update_max_states, tree->state_count);
                return PULSE_OK;
            };
            api.set_states = [](void* p, uint64_t, const PulseUiState* values, uint32_t count) -> PulseStatus {
                auto& h = *static_cast<Host*>(p);
                for (uint32_t i = 0; i < count; ++i) h.all_states[Str(values[i].key)] = Str(values[i].value);
                for (uint32_t i = 0; i < count; ++i) if (Str(values[i].key) == "material") h.ui_material = Str(values[i].value);
                for (uint32_t i = 0; i < count; ++i) if (Str(values[i].key) == "label_style") h.ui_label = Str(values[i].value);
                return PULSE_OK;
            };
            std::memcpy(out, &api, size); return PULSE_OK;
        }
        return PULSE_ERROR_UNAVAILABLE;
    }
    void SelectKey(const char* k, const char* value) {
        PulseUiStateChange change{};
        const std::string key = k, val = value;
        change.key = Sv(key); change.value = Sv(val); change.source_mask = PULSE_UI_STATE_USER;
        PulseUiStateBatch batch{}; batch.changes = &change; batch.count = 1;
        state(state_user, 1, &batch);
    }
    void Command(const std::string& id) { auto at=command_callbacks.find(id);if(at!=command_callbacks.end())at->second.first(at->second.second,1,Sv(id)); }
    void Select(const char* value) { SelectKey("material", value); }
    void Load(const char* json, uint64_t version) {
        stored=json;
        auto cb = get; auto* user = get_user; get = nullptr;
        const std::string key = "desktop.preferences", value = json;
        PulseSetting setting{Sv(key), Sv(value)};
        PulseResourcesReply reply{}; reply.status = PULSE_OK; reply.settings = {version, &setting, 1, 0};
        cb(user, &reply);
    }
    void LoadEmpty(uint64_t version) {
        stored.clear();
        auto cb = get; auto* user = get_user; get = nullptr;
        PulseResourcesReply reply{}; reply.status = PULSE_OK; reply.settings = {version, nullptr, 0, 0};
        cb(user, &reply);
    }
    void LoadError(const char* err) {
        auto cb = get; auto* user = get_user; get = nullptr;
        const std::string code = err ? err : "io_error";
        PulseResourcesReply reply{}; reply.status = PULSE_ERROR_STATE; reply.error = Sv(code);
        cb(user, &reply);
    }
    void SaveReply(bool conflict, uint64_t version) {
        if (!set) return;
        if(!conflict)stored=inflight_value;
        auto cb = set; auto* user = set_user; set = nullptr;
        const std::string error = "version_conflict";
        PulseResourcesReply reply{}; reply.status = conflict ? PULSE_ERROR_STATE : PULSE_OK;
        if (conflict) reply.error = Sv(error);
        reply.settings.version = version; cb(user, &reply);
    }
};

// V2 uses a separate model/events adapter for each panel, but one resource store.
struct TabHost {
    Host storage;
    std::map<uint64_t, Host> panels;
    std::vector<std::string> ids;
    size_t reject_at = 0;
    static PulseStatus PULSE_CALL Query(void* ctx, PulseStringView name, uint32_t version, void* out, uint32_t size) {
        auto& self = *static_cast<TabHost*>(ctx);
        if (Str(name) != PULSE_SETTINGS_PAGES_INTERFACE_NAME || version != PULSE_SETTINGS_PAGES_VERSION_2)
            return Host::Query(&self.storage, name, version, out, size);
        if (size != sizeof(PulseSettingsPagesV2)) return PULSE_ERROR_ARGUMENT;
        PulseSettingsPagesV2 api{};
        api.context = ctx;
        api.create_tab = [](void* p, const PulseSettingsTabDesc* d, const PulseUiModelTree* t, uint64_t* id) -> PulseStatus {
            auto& h = *static_cast<TabHost*>(p);
            if (!d || !t || d->size != sizeof(*d) || d->order != static_cast<int32_t>(h.ids.size()) ||
                h.reject_at == h.ids.size() + 1) return PULSE_ERROR_ARGUMENT;
            h.ids.push_back(Str(d->id));
            *id = h.ids.size();
            auto& panel = h.panels[*id];
            PulseSettingsPagesV1 v1{};
            Host::Query(&panel, Sv(PULSE_SETTINGS_PAGES_INTERFACE_NAME), 1, &v1, sizeof(v1));
            uint64_t unused = 0;
            return v1.create(&panel, d->title, t, &unused);
        };
        api.query = [](void* p, uint64_t id, PulseStringView n, uint32_t v, void* o, uint32_t bytes) -> PulseStatus {
            auto& panels = static_cast<TabHost*>(p)->panels;
            if (!panels.contains(id)) return PULSE_ERROR_ARGUMENT;
            return Host::Query(&panels.at(id), n, v, o, bytes);
        };
        api.remove = [](void* p, uint64_t id) -> PulseStatus {
            return static_cast<TabHost*>(p)->panels.erase(id) ? PULSE_OK : PULSE_ERROR_ARGUMENT;
        };
        std::memcpy(out, &api, size);
        return PULSE_OK;
    }
};
}
int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--ai-visibility") == 0) {
        Host storage;
        PulseHostV1 api{sizeof(PulseHostV1), 1, &storage, Host::Query};
        pulse::desktop::plugin::DesktopSettingsPage page;
        std::vector<std::string> invoked;
        std::string ai_binding;
        int failed = 0;
        const auto check = [&](bool ok, const char* name) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            failed += !ok;
        };
        model_capture = [&](const PulseUiModelTree* tree) {
            const auto walk = [&](auto&& visit, const PulseUiModelNode& node) -> void {
                if (Str(node.id) == "ai-row" && node.visible_binding.present)
                    ai_binding = Str(node.visible_binding.value);
                if (node.children.present)
                    for (uint32_t i = 0; i < node.children.count; ++i) visit(visit, node.children.data[i]);
            };
            walk(walk, *tree->root);
        };
        check(page.Open(&api, {}, [&](std::string_view cmd) { invoked.emplace_back(cmd); }, false) == PULSE_OK,
            "open desktop settings while AI assistant is off");
        model_capture = nullptr;
        check(ai_binding == "state.ai_organize_enabled" && storage.all_states["ai_organize_enabled"] == "false",
            "row containing title, description and button is hidden in initial SDK model");
        storage.Command("cmd.ai_organize");
        storage.Command("reorganize-desktop");
        check(invoked == std::vector<std::string>{"reorganize-desktop"}, "reject stale AI click but retain rule action");
        page.SetAiOrganizerEnabled(true);
        storage.Command("cmd.ai_organize");
        check(storage.all_states["ai_organize_enabled"] == "true" && invoked.size() == 2 &&
              invoked.back() == "cmd.ai_organize", "enable restores the row and AI action on the same page");
        page.SetAiOrganizerEnabled(false);
        storage.Command("cmd.ai_organize");
        check(storage.all_states["ai_organize_enabled"] == "false" && invoked.size() == 2,
            "disable hides the live row and rejects queued clicks");
        return failed != 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--glass-persistence") == 0) {
        using namespace pulse::desktop;
        using plugin::DesktopPrefs;
        int failed=0;
        const auto check=[&](bool ok,const char* name){std::printf("[%s] %s\n",ok?"PASS":"FAIL",name);failed+=!ok;};
        Host storage; storage.enforce_value_limit=true;
        PulseHostV1 api{sizeof(PulseHostV1),1,&storage,Host::Query};
        plugin::DesktopSettingsPage settings;
        check(settings.Open(&api,{}, {})==PULSE_OK,"open isolated persistence controller");
        storage.Load("{\"material\":5,\"glass_preset\":2,\"glass_thickness\":44,\"glass_ior\":188,\"glass_disp_gain\":22,\"glass_glare\":108,\"glass_angle\":-38,\"glass_frost\":0}",269);
        check(settings.Prefs().glass_preset==2 && settings.Prefs().glass_glare==108,"legacy preset is loaded without silently replacing user choice");
        settings.UpdateFromHostProcess(settings.Prefs());
        storage.SaveReply(false,270);
        storage.Command("glass-reference-reset");
        std::printf("RESET_PAYLOAD_BYTES=%zu\n",storage.written.size());
        check(storage.written.size()<=1024 && storage.set && storage.rejected_values==0,"reset passes real SDK 1024-byte single-value limit");
        const auto reset=DesktopPrefs::FromJson(storage.written);
        const DesktopPrefs fresh;
        check(reset.glass_options==fresh.glass_options && reset.glass_reference && reset.glass_preset==5 && reset.glass_frost==fresh.glass_frost,"persisted reset equals fresh optical defaults including legacy frost");
        storage.SaveReply(false,271);
        const auto persisted=storage.stored;
        settings.Close();
        Host reopened; reopened.enforce_value_limit=true;
        PulseHostV1 api2{sizeof(PulseHostV1),1,&reopened,Host::Query};
        settings.Open(&api2,{},{}); reopened.Load(persisted.c_str(),271);
        check(settings.Prefs().glass_options==fresh.glass_options && settings.Prefs().glass_reference && settings.Prefs().glass_preset==5,"restart loads reset instead of stale thick-prism preset");
        auto custom=settings.Prefs(); custom.glass_preset=4; custom.glass_reference=true;
        for(const auto& field:kGlassOpticalFields) custom.glass_options.*(field.member)=field.min+(field.max-field.min)*0.371234567891234;
        custom.glass_options.blur_edge=false;
        for(int i=0;i<10;++i)custom.weather_city+=L"中\"\\\n";
        settings.UpdateFromHostProcess(custom);
        std::printf("CUSTOM_PAYLOAD_BYTES=%zu\n",reopened.written.size());
        const auto roundtrip=DesktopPrefs::FromJson(reopened.written);
        check(reopened.written.size()<=1024 && reopened.set && reopened.rejected_values==0,"all custom fractional optical fields plus escaped city fit SDK limit");
        check(roundtrip==custom,"custom optics and non-optical preferences roundtrip exactly");
        reopened.SaveReply(false,272);
        reopened.reject_submission=true;
        settings.UpdateFromHostProcess(custom);
        reopened.reject_submission=false;
        settings.UpdateFromHostProcess(custom);
        check(reopened.set!=nullptr && reopened.expected_version==272,"immediate API rejection does not wedge later save");
        reopened.SaveReply(false,273);
        reopened.synchronous_failure=true;
        const auto before=reopened.saves;
        settings.UpdateFromHostProcess(custom);
        check(reopened.saves==before+1 && reopened.set==nullptr,"synchronous failure has no recursive retry loop");
        reopened.synchronous_failure=false;
        settings.UpdateFromHostProcess(custom);
        check(reopened.set!=nullptr,"save remains retryable after synchronous failure");
        reopened.SaveReply(false,274);
        auto newer=custom;newer.glass_options.glare_factor=35.125;newer.glass_preset=4;
        settings.UpdateFromHostProcess(newer);reopened.SaveReply(true,275);
        if(reopened.get)reopened.Load(persisted.c_str(),275);
        check(DesktopPrefs::FromJson(reopened.written).glass_options==newer.glass_options && reopened.expected_version==275,"version-conflict reload keeps latest custom edit and retries");
        reopened.SaveReply(false,276);
        auto extreme=newer;
        extreme.weather_city=std::wstring(40,L'\x01');
        for(const auto& field:kGlassOpticalFields)extreme.glass_options.*(field.member)=field.min==0?1.234567890123456e-200:field.max;
        settings.UpdateFromHostProcess(extreme);
        std::printf("EXTREME_PAYLOAD_BYTES=%zu\n",reopened.written.size());
        check(reopened.written.size()<=1024 && DesktopPrefs::FromJson(reopened.written)==extreme,"exponent values and forty fully escaped characters fit and roundtrip");
        reopened.SaveReply(false,277);
        auto preserved=extreme;
        preserved.ApplyJson("{\"prefs_schema\":99,\"values\":[],\"optics\":[]}");
        check(preserved==extreme,"unknown persistence schema leaves existing custom state unchanged");
        preserved.ApplyJson("{\"prefs_schema\":1,\"values\":[1],\"optics\":[]}");
        check(preserved==extreme,"truncated persistence arrays leave existing custom state unchanged");
        reopened.synchronous_conflict=true;reopened.synchronous_load=true;
        const auto conflict_start=reopened.saves;
        settings.UpdateFromHostProcess(newer);
        check(reopened.saves>conflict_start && reopened.saves<=conflict_start+4,"inline conflict and reload loop has bounded work without recursion");
        reopened.synchronous_conflict=false;reopened.synchronous_load=false;
        settings.UpdateFromHostProcess(newer);
        check(reopened.set!=nullptr && DesktopPrefs::FromJson(reopened.written).glass_options==newer.glass_options,"bounded conflicts retain edits for next explicit retry");
        reopened.SaveReply(false,280);
        settings.Close();
        std::printf("GLASS_PERSISTENCE_RESULT failed=%d\n",failed);
        return failed?1:0;
    }
    Host h; PulseHostV1 host{sizeof(PulseHostV1), 1, &h, Host::Query};
    pulse::desktop::plugin::DesktopSettingsPage page;
    int failed = 0;
    auto check = [&](bool ok, const char* name) { std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name); failed += !ok; };
    {
        TabHost tabs;
        PulseHostV1 api{sizeof(PulseHostV1), 1, &tabs, TabHost::Query};
        pulse::desktop::plugin::DesktopSettingsPage controller;
        std::vector<std::string> invoked;
        if (controller.Open(&api, {}, [&](std::string_view cmd) { invoked.emplace_back(cmd); }) != PULSE_OK ||
            tabs.panels.size() != 5 || !tabs.storage.get) return 1;
        check(tabs.ids == std::vector<std::string>{"common", "dock", "appearance", "widgets", "pulse"},
              "five ordered native settings tabs share the package resource store");
        tabs.storage.Load("{}", 10);
        auto& common = tabs.panels.at(1);
        auto& dock = tabs.panels.at(2);
        auto& appearance = tabs.panels.at(3);
        auto& widgets = tabs.panels.at(4);
        auto& integration = tabs.panels.at(5);
        // Compare actual controls (not just state definitions) including every conditional branch.
        Host legacy;
        PulseHostV1 legacy_api{sizeof(PulseHostV1), 1, &legacy, Host::Query};
        pulse::desktop::plugin::DesktopSettingsPage single;
        if (single.Open(&legacy_api, {}, {}) != PULSE_OK) return 1;
        legacy.Load("{}", 10);
        bool complete = true;
        std::set<std::string> coverage;
        for (int i = 0; i < 8; ++i) {
            const auto tab = std::to_string(i);
            widgets.SelectKey("w_tab", tab.c_str());
            legacy.SelectKey("w_tab", tab.c_str());
            std::set<std::string> combined;
            for (const auto& [id, panel] : tabs.panels) {
                for (const auto& key : panel.controls) {
                    if (!combined.insert(key).second || !panel.all_states.contains(key)) complete = false;
                }
            }
            if (combined != legacy.controls) complete = false;
            coverage.insert(combined.begin(), combined.end());
        }
        std::printf("[INFO] V2 distinct control keys: %zu\n", coverage.size());
        check(complete && coverage.size() >= 60 && tabs.storage.saves == 0 && common.updates == 0 && dock.updates == 0,
              "all eight widget views match single-page controls without writes or rebuilding other tabs");
        common.SelectKey("desktop_mode_full", "true");
        check(dock.all_states["dock_enabled"] == "true" && dock.all_states["stage_manager"] == "true" &&
              dock.all_states["dock_taskbar"] == "true", "full preset synchronizes the Dock panel");
        dock.SelectKey("dock_display", "2");
        dock.SelectKey("dock_pos", "1");
        check(dock.all_states["dock_fixed"] == "true" && dock.all_states["dock_style"] == "1" &&
              dock.all_states["dock_can_magnify"] == "true", "fixed screen and side docking reveal matching controls");
        dock.SelectKey("dock_style", "0");
        dock.SelectKey("stage_manager", "false");
        check(common.all_states["desktop_mode_custom"] == "true" && dock.all_states["dock_pos"] == "0" &&
              dock.all_states["dock_can_magnify"] == "false", "Flow forces bottom and reports custom preset to Common");
        appearance.SelectKey("material", "5");
        appearance.SelectKey("wp_kind", "1");
        controller.SetVideoWallpaperStatus("sample.mp4", "ready");
        controller.SetStatusText("ok");
        controller.SetAiOrganizerEnabled(false);
        check(appearance.all_states["is_liquid_glass"] == "true" && appearance.all_states["is_video_wallpaper"] == "true" &&
              appearance.all_states["video_status"].starts_with("sample.mp4") && common.all_states["status"] == "ok" &&
              common.all_states["ai_organize_enabled"] == "false" && !common.all_states.contains("video_status"),
              "async video and AI status stay on their owning panels");
        widgets.SelectKey("w_tab", "4");
        widgets.Command("pick-photo-folder");
        appearance.Command("pick-video-wallpaper");
        common.Command("run-health");
        check(invoked == std::vector<std::string>{"pick-photo-folder", "pick-video-wallpaper", "run-health"},
              "commands on independent adapters route once to the controller");
        integration.SelectKey("sync_tray", "false");
        tabs.storage.SaveReply(false, 11);
        tabs.storage.SaveReply(false, 12);
        check(pulse::desktop::plugin::DesktopPrefs::FromJson(tabs.storage.stored) == controller.Prefs() &&
              !controller.Prefs().sync_tray && controller.Prefs().material == 5,
              "changes across tabs survive coalesced save and reload");
        controller.Close();
        check(tabs.panels.empty(), "close removes every V2 panel");
        TabHost partial;
        partial.reject_at = 3;
        api.context = &partial;
        check(controller.Open(&api, {}, {}) == PULSE_OK && partial.panels.empty() && partial.storage.state &&
              partial.storage.controls.contains("material") && partial.storage.controls.contains("dock_enabled") &&
              partial.storage.controls.contains("w_tab"), "partial tab creation rolls back to the full V1 page");
        controller.Close();
    }
    check(page.Open(&host, {}, {}) == PULSE_OK && h.state && h.get, "real settings controller starts asynchronous load");
    check(h.initial_ui_material == "1" && h.initial_ui_opacity == "3" &&
          page.Prefs().material == 1 && page.Prefs().opacity_percent == 60 &&
          !page.Prefs().dock.enabled && !page.Prefs().dock.hide_taskbar && page.Prefs().dock.stage_manager == 0 &&
          h.all_states["desktop_mode_only"] == "true" && h.all_states["stage_manager"] == "false",
          "default appearance is Acrylic (1) at 60% opacity, organizing without Dock, taskbar takeover or Stage");
    {
        using pulse::desktop::plugin::DesktopPrefs;
        const auto fresh_empty = DesktopPrefs::FromJson("{}");
        check(fresh_empty.material == 1 && !fresh_empty.dock.enabled && fresh_empty.opacity_percent == 60 &&
              fresh_empty.organize && !fresh_empty.dock.hide_taskbar && fresh_empty.dock.stage_manager == 0,
              "empty persisted JSON defaults to Acrylic (1) with only organization active");
        const auto legacy = DesktopPrefs::FromJson(R"({"dock":"d1;1,1,2,0,56,0,178,0"})");
        check(legacy.dock.enabled && legacy.dock.hide_taskbar && legacy.dock.stage_manager == 2 &&
              legacy.dock.position == 1 && legacy.dock.icon_size == 56,
              "an original 8-field d1 keeps its old taskbar choice and leaves Stage unspecified");
        pulse::desktop::DockPrefs host_dock{};
        host_dock.stage_manager = 1;
        check(pulse::desktop::DecodeDockPrefs(pulse::desktop::EncodeDockPrefs(legacy.dock), host_dock) &&
              host_dock.stage_manager == 1 && host_dock.position == 1 &&
              pulse::desktop::DecodeDockPrefs(L"d1;1,0,0,1,48,1,152,1,0,0,0,1,0", host_dock) &&
              host_dock.stage_manager == 1 && !host_dock.hide_taskbar,
              "legacy 13-field d1 and re-encoded unknown Stage both preserve an existing host choice");
    }
    h.Select("4"); h.Load("{\"material\":3}", 5);
    check(page.Prefs().material == 4 && h.ui_material == "4" && h.expected_version == 5 && pulse::desktop::plugin::DesktopPrefs::FromJson(h.written).material == 4,
          "None selection survives a delayed initial persisted MicaAlt reply");
    h.SaveReply(false, 6);
    h.Select("2"); h.SaveReply(true, 7);
    h.Select("4"); h.Load("{\"material\":3}", 7);
    check(page.Prefs().material == 4 && h.ui_material == "4" && h.expected_version == 7 && pulse::desktop::plugin::DesktopPrefs::FromJson(h.written).material == 4,
          "None survives version-conflict reload and is retried with the current version");
    h.SaveReply(false, 8);
    page.Close();
    Host clean; PulseHostV1 clean_host{sizeof(PulseHostV1), 1, &clean, Host::Query};
    check(page.Open(&clean_host, {}, {}) == PULSE_OK, "reopen settings controller");
    clean.Load("{\"material\":4}", 8);
    check(page.Prefs().material == 4 && clean.ui_material == "4", "persisted None loads when no newer edits exist");
    clean.Select("1"); clean.Select("4"); clean.SaveReply(false, 9);
    check(page.Prefs().material == 4 && clean.expected_version == 9 && pulse::desktop::plugin::DesktopPrefs::FromJson(clean.written).material == 4,
          "rapid Acrylic to None edits during an in-flight save keep the last choice");
    clean.SaveReply(false, 10);

    // LiquidGlass (5), dispersion/live-rate roundtrip, unknown material fallback, and SDK ui_tree.cpp budget check
    std::printf("[INFO] settings_tree nodes=%zu/384 depth=%zu/12 states=%zu/128 id=%zu/64 opt=%zu/128 canvas=%zu/4096 text=%zu/1024\n",
                clean.tree_nodes, clean.tree_max_depth, clean.tree_states,
                clean.tree_max_id, clean.tree_max_opt, g_max_canvas_opt, clean.tree_max_text);
    check(clean.tree_nodes > 0 && clean.tree_nodes <= 384 &&
          clean.tree_max_depth <= 12 && clean.tree_states <= 128 &&
          clean.tree_max_id <= 64 && clean.tree_max_opt <= 128 && g_max_canvas_opt <= 4096 && clean.tree_max_text <= 1024,
          "settings UI tree stays within Pulse SDK ui_tree.cpp node, depth, state, and string limits");

    clean.Select("5");
    clean.SaveReply(false, 11);
    check(clean.all_states["is_liquid_glass"] == "true",
          "selecting LiquidGlass reveals curated glass mode and rate controls");
    clean.SelectKey("glass_mode", "3"); // 流光棱镜 -> preset 2
    clean.SaveReply(false, 12);
    check(page.Prefs().glass_preset == 2 && clean.all_states["glass_mode"] == "3",
          "glass_mode=3 selects Prism (preset 2) and syncs UI state");
    clean.SelectKey("glass_mode", "2"); // 柔雾凝脂 -> preset 3
    clean.SaveReply(false, 13);
    check(page.Prefs().glass_preset == 3 && clean.all_states["glass_mode"] == "2",
          "glass_mode=2 selects Frosted (preset 3) and syncs UI state");
    clean.SelectKey("glass_mode", "0"); // 清透水滴 -> preset 5
    clean.SaveReply(false, 14);
    check(page.Prefs().glass_preset == 5 && clean.all_states["glass_mode"] == "0",
          "glass_mode=0 selects Clear Droplet (preset 5) and syncs UI state");
    clean.SelectKey("glass_preset", "2"); // DeepPrism -> thick=44, ior=188, disp=22, glare=108, angle=-38, frost=0
    clean.SaveReply(false, 15);
    check(page.Prefs().material == 5 && page.Prefs().glass_preset == 2 &&
          page.Prefs().glass_thickness == 44 && page.Prefs().glass_ior_x100 == 188 &&
          page.Prefs().glass_dispersion == 22 && page.Prefs().glass_frost == 0 &&
          pulse::desktop::plugin::DesktopPrefs::FromJson(clean.written).glass_preset == 2 &&
          pulse::desktop::plugin::DesktopPrefs::FromJson(clean.written).glass_ior_x100 == 188 &&
          pulse::desktop::plugin::DesktopPrefs::FromJson(clean.written).glass_dispersion == 22,
          "LiquidGlass DeepPrism preset applies full Studio optical fields and serializes them");
    clean.SelectKey("glass_frost", "3"); // 60% stop -> switches glass_preset to Custom (4)
    clean.SaveReply(false, 16);
    clean.SelectKey("glass_rate", "0");
    check(page.Prefs().glass_preset == 4 && page.Prefs().glass_frost == 60 &&
          page.Prefs().glass_live_rate == 0 &&
          pulse::desktop::plugin::DesktopPrefs::FromJson(clean.written).glass_preset == 4 &&
          pulse::desktop::plugin::DesktopPrefs::FromJson(clean.written).glass_frost == 60 &&
          pulse::desktop::plugin::DesktopPrefs::FromJson(clean.written).glass_live_rate == 0,
          "Glass frost slider switches preset to Custom (4) and serializes cleanly");
    clean.SaveReply(false, 17);
    clean.Select("1");
    clean.SaveReply(false, 18);
    check(clean.all_states["is_liquid_glass"] == "false",
          "switching away from LiquidGlass hides curated glass mode controls");
    page.Close();

    Host compat; PulseHostV1 compat_host{sizeof(PulseHostV1), 1, &compat, Host::Query};
    check(page.Open(&compat_host, {}, {}) == PULSE_OK, "open settings controller for forward-compat check");
    compat.Load("{\"material\":99,\"glass_disp\":9,\"glass_rate\":7,\"glass_ior\":999,\"glass_angle\":-250}", 15);
    check(page.Prefs().material == 1 && compat.ui_material == "1" &&
          page.Prefs().glass_dispersion == 20 && page.Prefs().glass_live_rate == 2 &&
          page.Prefs().glass_ior_x100 == 400 && page.Prefs().glass_glare_angle == -180,
          "unknown future material downgrades safely, migrates legacy glass_disp, and clamps optical ranges");
    page.Close();
    for (int style=0;style<4;++style) {
        Host labels; PulseHostV1 labels_host{sizeof(PulseHostV1),1,&labels,Host::Query};
        check(page.Open(&labels_host,{}, {})==PULSE_OK,"open isolated label settings fixture");
        labels.Load("{}",20);
        const auto value=std::to_string(style);
        labels.SelectKey("label_style",value.c_str());
        const auto restored=pulse::desktop::plugin::DesktopPrefs::FromJson(page.Prefs().ToJson());
        check(page.Prefs().label_style==style&&restored.label_style==style,
              "all four label values retain numeric identity through selection and JSON");
        check(labels.label_options.size()==4&&!labels.label_options[3].empty(),
              "settings tree exposes four options with catalog-backed Normal text");
        page.Close();
    }
    {
        // 桌面模式: the two cards are a radio pair, the desktop is told through a host command, and every row has its icon.
        Host m; PulseHostV1 m_host{sizeof(PulseHostV1), 1, &m, Host::Query};
        std::vector<std::string> sent;
        size_t icons = 0;
        std::string actions_binding;
        model_capture = [&](const PulseUiModelTree* tree) {
            icons = 0;
            const auto walk = [&](auto&& visit, const PulseUiModelNode& node) -> void {
                const std::string id = Str(node.id);
                if (node.type == PULSE_UI_MODEL_CANVAS && id.size() > 3 && id.ends_with("-ic")) ++icons;
                if (id == "actions-card" && node.visible_binding.present) actions_binding = Str(node.visible_binding.value);
                if (node.children.present)
                    for (uint32_t i = 0; i < node.children.count; ++i) visit(visit, node.children.data[i]);
            };
            walk(walk, *tree->root);
        };
        check(page.Open(&m_host, {}, [&](std::string_view cmd) { sent.emplace_back(cmd); }) == PULSE_OK,
              "open desktop mode fixture");
        m.Load("{}", 40);
        model_capture = nullptr;
        std::printf("[INFO] settings row icons: %zu\n", icons);
        check(icons >= 20 && actions_binding == "state.organize", "rows carry icons; 整理 actions follow the organize state");
        check(m.all_states["view_mode_0"] == "true" && m.all_states["view_mode_1"] == "false", "default mode is 整理 + 小组件");
        m.SelectKey("view_mode_1", "true");
        check(!page.Prefs().organize && page.Prefs().tiles && m.all_states["view_mode_0"] == "false" &&
              m.all_states["organize"] == "false" && !sent.empty() && sent.back() == "desktop-view-widgets",
              "只显示小组件 turns organize off, keeps widgets, and asks the desktop through desktop-view-widgets");
        m.SelectKey("view_mode_0", "false");   // the radio's echo for the card that was turned off
        check(!page.Prefs().organize && sent.back() == "desktop-view-widgets", "the deselect echo does not flip the mode back");
        m.SelectKey("view_mode_0", "true");
        check(page.Prefs().organize && m.all_states["view_mode_1"] == "false" && sent.back() == "desktop-view-organize",
              "整理 + 小组件 switches back through desktop-view-organize");
        m.SelectKey("tiles", "false");
        check(!page.Prefs().tiles && sent.back() == "desktop-tiles-off", "显示小组件 is forwarded to the desktop");
        m.SelectKey("dock_pos", "1");
        m.SelectKey("dock_size", "2");
        m.SelectKey("desktop_mode_dock", "true");
        check(page.Prefs().dock.enabled && !page.Prefs().dock.hide_taskbar && page.Prefs().dock.stage_manager == 0 &&
              m.all_states["desktop_mode_dock"] == "true" && m.all_states["dock_enabled"] == "true" &&
              m.all_states["dock_taskbar"] == "false" && m.all_states["stage_manager"] == "false",
              "With Dock leaves the taskbar visible and keeps Stage off");
        m.SelectKey("desktop_mode_full", "true");
        m.SelectKey("desktop_mode_dock", "false");
        check(page.Prefs().dock.enabled && page.Prefs().dock.hide_taskbar && page.Prefs().dock.stage_manager == 1 &&
              m.all_states["desktop_mode_full"] == "true" && m.all_states["desktop_mode_dock"] == "false" &&
              m.all_states["stage_manager"] == "true" && m.all_states["dock_taskbar"] == "true",
              "Full explicitly enables Dock, hides the taskbar and enables Stage, ignoring a radio deselection echo");
        const auto full = pulse::desktop::plugin::DesktopPrefs::FromJson(page.Prefs().ToPersistedJson());
        check(full.dock == page.Prefs().dock && !full.tiles && full.dock.position == 1 && full.dock.icon_size == 56,
              "preset changes survive compact persistence without replacing Dock placement, size or widget settings");
        m.SelectKey("stage_manager", "false");
        check(page.Prefs().dock.enabled && page.Prefs().dock.hide_taskbar && page.Prefs().dock.stage_manager == 0 &&
              m.all_states["desktop_mode_custom"] == "true" && m.all_states["desktop_mode_full"] == "false",
              "independent Stage switch leaves a custom Dock and taskbar configuration intact");
        m.SelectKey("desktop_mode_only", "true");
        check(!page.Prefs().dock.enabled && !page.Prefs().dock.hide_taskbar && page.Prefs().dock.stage_manager == 0 &&
              m.all_states["desktop_mode_only"] == "true" && m.all_states["desktop_mode_custom"] == "false" &&
              !page.Prefs().tiles && page.Prefs().dock.position == 1,
              "Organize only releases taskbar and Stage without resetting the user's other choices");
        m.SelectKey("stage_manager", "true");
        auto custom = page.Prefs();
        custom.dock.hide_mode = 2;
        check(page.ApplySyncFromHost(custom.ToJson()) && page.Prefs().dock == custom.dock &&
              !page.Prefs().dock.enabled && page.Prefs().dock.stage_manager == 1 &&
              m.all_states["desktop_mode_custom"] == "true" && m.all_states["stage_manager"] == "true",
              "Stage can run without Dock, and a host sync does not reapply a preset");
        m.SelectKey("view_mode_1", "true");
        m.SelectKey("desktop_mode_only", "true");
        check(page.Prefs().organize && m.all_states["view_mode_0"] == "true" &&
              sent.back() == "desktop-organize-on" && page.Prefs().dock.stage_manager == 0,
              "an explicit preset restores organization from the widgets-only view");
        page.Close();
    }
    {
        // 小组件: every widget's options fit the SDK's page limits, and the options survive save and reload.
        Host w; PulseHostV1 w_host{sizeof(PulseHostV1), 1, &w, Host::Query};
        w.enforce_value_limit = true;
        check(page.Open(&w_host, {}, {}) == PULSE_OK, "open widget settings fixture");
        w.Load("{}", 30);
        const size_t updates_before_tabs = w.updates;
        for (int tab = 1; tab < 8; ++tab) {
            const auto t = std::to_string(tab);
            w.SelectKey("w_tab", t.c_str());
        }
        std::printf("[INFO] widget tabs: updates=%zu max nodes=%zu/384 depth=%zu/12 states=%zu/128\n",
                    w.updates - updates_before_tabs, w.update_max_nodes, w.update_max_depth, w.update_max_states);
        check(w.updates - updates_before_tabs == 7 && w.update_max_nodes <= 384 && w.update_max_states <= 128,
              "every 小组件 tab (including 照片) rebuilds the page within the SDK node and state limits");
        w.SelectKey("w_scheme_3", "true");
        check(w.all_states["w_scheme_3"] == "true" && w.all_states["w_scheme_0"] == "false",
              "配色 option cards act as radios (the page unchecks the others)");
        w.Command("w-tint-2");
        check(w.update_max_nodes > 0, "a swatch click redraws the page");
        w.SelectKey("w_rotate", "false");
        w.SelectKey("w_seconds", "false");
        w.Command("w-city-del-3");      // 纽约 out (defaults 北京 东京 伦敦 纽约)
        w.Command("w-city-add-16");     // 悉尼 in
        w.Command("w-city-add-16");     // a city already shown is not added twice
        w.SelectKey("w_sys_cpu", "false");
        w.SelectKey("w_photo_int", "3"); // 60s
        w.SelectKey("w_photo_shuf", "true");
        w.SelectKey("w_photo_cap", "false");
        w.SelectKey("w_focus", "4");    // 45
        w.SelectKey("w_low", "3");      // 30%
        w.SelectKey("dock_enabled", "true");
        w.SelectKey("dock_pos", "1");   // 左侧
        w.SelectKey("dock_hide", "2");  // 自动隐藏
        w.SelectKey("dock_minfx", "1"); // 缩放 (2)
        w.SelectKey("dock_size", "2");  // 大 (56)
        w.SelectKey("dock_mag", "false");
        w.SelectKey("dock_sys", "false");
        w.SelectKey("dock_taskbar", "false");
        w.SelectKey("wp_kind", "1");
        w.SelectKey("video_fill", "1");
        page.SetVideoWallpaperStatus("海边日落.mp4", "正在播放");
        const auto& wp = page.Prefs().widgets;
        const auto& dp = page.Prefs().dock;
        check(page.Prefs().wallpaper_kind == 1 && page.Prefs().video_fill == 1 &&
              w.all_states["is_video_wallpaper"] == "true" &&
              w.all_states["video_status"].find("海边日落.mp4") != std::string::npos,
              "video wallpaper settings state, fill mode, and status sync cleanly");
        check(wp.scheme == 3 && !wp.tint_auto && wp.tint_argb == 0xFF5E5CE6u && !wp.stack_rotate &&
              !wp.clock_seconds && wp.world_cities.size() == 4 && wp.world_cities[3] == L"悉尼" &&
              wp.system_items == 0x1E && wp.photo_interval_s == 60 && wp.photo_shuffle && !wp.photo_caption &&
              wp.focus_min == 45 && wp.battery_low_pct == 30,
              "小组件 selections (including 叠放自动轮换 & 照片 tab) land in the prefs");
        check(dp.enabled && dp.position == 1 && dp.hide_mode == 2 && dp.minimize_effect == 2 &&
              dp.icon_size == 56 && !dp.magnification && !dp.system_area && !dp.hide_taskbar,
              "程序坞 Dock settings selections land in DesktopPrefs::dock");
        const auto restored = pulse::desktop::plugin::DesktopPrefs::FromJson(page.Prefs().ToPersistedJson());
        check(restored.widgets == wp && restored.dock == dp && w.all_states["w_is_tint"] == "true" &&
              restored.wallpaper_kind == 1 && restored.video_fill == 1,
              "小组件, Dock, and video wallpaper prefs survive the persisted form and reveal the tint row");
        w.Command("w-tint-0");
        for (int i = 0; i < 5; ++i) w.Command("w-city-del-0");
        check(page.Prefs().widgets.tint_auto && page.Prefs().widgets.world_cities.size() == 1 &&
              page.Prefs().widgets.world_cities[0] == L"悉尼",
              "取自壁纸 brings back the wallpaper tint; removing chips keeps the last city");
        w.Command("w-city-add-1");      // 上海
        check(page.Prefs().widgets.world_cities.size() == 2 && page.Prefs().widgets.world_cities[1] == L"上海",
              "添加城市 appends after the cities already shown");
        for (const char* key : {"w_sys_mem", "w_sys_vram", "w_sys_disk", "w_sys_net"}) w.SelectKey(key, "false");
        check(page.Prefs().widgets.system_items != 0, "turning every 系统 item off keeps one");
        pulse::desktop::plugin::DesktopPrefs big = page.Prefs();
        big.weather_city = std::wstring(40, L'\u6D4B');
        big.widgets.world_cities = {L"奥克兰", L"温哥华", L"莫斯科", L"新加坡"};
        const auto persisted = big.ToPersistedJson();
        std::printf("[INFO] largest persisted prefs: %zu/1024 bytes\n", persisted.size());
        check(persisted.size() <= 1024, "the largest persisted prefs stay within the SDK's 1024-byte value limit");
        page.Close();
    }
    {
        // Reinstall/restart preservation regressions:
        // (1) Hello + host status sync arriving before async settings_get must never push defaults
        //     or poison dirty_while_busy_ and overwrite saved Liquid Glass + video wallpaper.
        pulse::desktop::plugin::DesktopPrefs saved{};
        saved.material = 5;
        saved.glass_preset = 4;
        saved.glass_live_rate = 2;
        saved.glass_options.thickness = 32.5;
        saved.glass_options.ior = 1.62;
        saved.glass_options.dispersion = 14.0;
        saved.glass_options.glare_factor = 77.0;
        saved.wallpaper_kind = 1;
        saved.video_fill = 1;
        const std::string saved_persisted = saved.ToPersistedJson();

        Host h_race; PulseHostV1 host_race{sizeof(PulseHostV1), 1, &h_race, Host::Query};
        std::vector<pulse::desktop::plugin::DesktopPrefs> pushed_to_host;
        int sync_requests = 0;
        check(page.Open(&host_race,
                        [&](const pulse::desktop::plugin::DesktopPrefs& p, bool) { pushed_to_host.push_back(p); },
                        {}, true,
                        [&]() { ++sync_requests; }) == PULSE_OK,
              "reinstall race: open page with pending async settings_get");
        check(!page.InitialLoadComplete() && !page.HasAuthoritativePrefs(),
              "reinstall race: page reports initial load incomplete before settings_get completes");
        check(page.OnHostHello().empty(),
              "reinstall race: Hello before settings_get defers SettingsSync instead of sending defaults");
        // Simulate host sending a status/settings echo while settings_get is still in flight.
        check(!page.ApplySyncFromHost("{\"material\":1,\"wallpaper_kind\":0,\"video_fill\":0}"),
              "reinstall race: host sync during initial load does not mutate prefs or trigger save");
        check(h_race.saves == 0 && pushed_to_host.empty(),
              "reinstall race: zero saves or default pushes while settings_get is pending");
        h_race.Load(saved_persisted.c_str(), 42);
        check(page.InitialLoadComplete() && page.HasAuthoritativePrefs() &&
              page.Prefs().material == 5 && page.Prefs().glass_live_rate == 2 &&
              page.Prefs().glass_options == saved.glass_options &&
              page.Prefs().wallpaper_kind == 1 && page.Prefs().video_fill == 1 &&
              pushed_to_host.size() == 1 && pushed_to_host.back().material == 5 &&
              pushed_to_host.back().wallpaper_kind == 1 && h_race.saves == 0 && sync_requests == 0,
              "reinstall race: delayed settings_get restores Liquid Glass + video wallpaper and pushes real prefs");
        // No-op status echo after load must not spam extension-settings writes.
        check(!page.ApplySyncFromHost(saved.ToJson()) && h_race.saves == 0,
              "reinstall race: identical host status echo does not rewrite extension-settings");
        page.Close();

        // (2) Empty extension-settings on reinstall/upgrade must request host sync instead of
        //     overwriting desktop_layout_state.json with compile-time defaults.
        Host h_empty; PulseHostV1 host_empty{sizeof(PulseHostV1), 1, &h_empty, Host::Query};
        pushed_to_host.clear();
        sync_requests = 0;
        check(page.Open(&host_empty,
                        [&](const pulse::desktop::plugin::DesktopPrefs& p, bool) { pushed_to_host.push_back(p); },
                        {}, true,
                        [&]() { ++sync_requests; }) == PULSE_OK,
              "empty store: open page with pending async settings_get");
        check(page.OnHostHello().empty(), "empty store: Hello deferred while loading");
        h_empty.LoadEmpty(0);
        check(page.InitialLoadComplete() && !page.HasAuthoritativePrefs() &&
              pushed_to_host.empty() && sync_requests == 1,
              "empty store: empty settings_get does not push defaults and requests host sync");
        check(page.ApplySyncFromHost(saved.ToJson()) && page.HasAuthoritativePrefs() &&
              page.Prefs().material == 5 && page.Prefs().glass_live_rate == 2 &&
              page.Prefs().glass_options == saved.glass_options &&
              page.Prefs().wallpaper_kind == 1 && page.Prefs().video_fill == 1 &&
              h_empty.saves == 1 &&
              pulse::desktop::plugin::DesktopPrefs::FromJson(h_empty.written).material == 5 &&
              pulse::desktop::plugin::DesktopPrefs::FromJson(h_empty.written).wallpaper_kind == 1,
              "empty store: host sync response adopts and persists Liquid Glass + video wallpaper");
        h_empty.SaveReply(false, 1);
        check(!page.ApplySyncFromHost(saved.ToJson()) && h_empty.saves == 1,
              "empty store: subsequent identical host sync does not write again");
        page.Close();

        // (3) settings_get error before Hello must request host sync (never push defaults).
        Host h_err; PulseHostV1 host_err{sizeof(PulseHostV1), 1, &h_err, Host::Query};
        pushed_to_host.clear();
        check(page.Open(&host_err,
                        [&](const pulse::desktop::plugin::DesktopPrefs& p, bool) { pushed_to_host.push_back(p); },
                        {}) == PULSE_OK,
              "load error: open page");
        h_err.LoadError("io_error");
        check(page.InitialLoadComplete() && !page.HasAuthoritativePrefs() &&
              pushed_to_host.empty() &&
              page.OnHostHello() == "{\"request_host_sync\":true}",
              "load error: Hello requests host sync instead of overwriting host with defaults");
        page.Close();

        // (4) Fast settings_get completing before Hello sends persisted Liquid Glass + video on Hello.
        Host h_fast; PulseHostV1 host_fast{sizeof(PulseHostV1), 1, &h_fast, Host::Query};
        check(page.Open(&host_fast, {}, {}) == PULSE_OK, "fast load: open page");
        h_fast.Load(saved_persisted.c_str(), 99);
        const std::string hello_sync = page.OnHostHello();
        const auto hello_prefs = pulse::desktop::plugin::DesktopPrefs::FromJson(hello_sync);
        check(!hello_sync.empty() && hello_prefs.material == 5 && hello_prefs.glass_live_rate == 2 &&
              hello_prefs.glass_options == saved.glass_options &&
              hello_prefs.wallpaper_kind == 1 && hello_prefs.video_fill == 1,
              "fast load: Hello sends persisted Liquid Glass + video wallpaper");
        page.Close();
    }
    for (const auto& e : g_validator_errors) std::printf("[INFO] validator: %s\n", e.c_str());
    check(g_validated_trees > 0 && g_validator_errors.empty(), "every settings tree passes Pulse's ConvertUiModel/ui_tree validation");
    std::printf("SETTINGS_RESULT failed=%d\n", failed);
    return failed ? 1 : 0;
}

