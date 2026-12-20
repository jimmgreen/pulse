#include "ui_adapter.h"
#include "../../../common/json_value.h"
#include "../../../ui/extension_panel.h"
#include "diagnostics_adapter.h"
#include "dock_container.h"
#include "panel_drop.h"
#include "ui_model.h"
#include "ui_data_adapter.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

namespace pulse::extensions::native {
namespace {
std::atomic<uint64_t> next_identity{0};
// Single-occupant host slots (WORKSPACE). Multi-panel dock placements
// (SIDEBAR / SIDEBAR_RIGHT / BOTTOM) and legacy_sidebars live in DockContainer.
std::map<std::pair<HWND, uint32_t>, const void *> mount_slots;
struct PauseData {
    UiDataAdapter &data;
    explicit PauseData(UiDataAdapter &value) : data(value) { data.Pause(true); }
    ~PauseData() { data.Pause(false); }
};
bool Text(PulseStringView input, std::string &output, size_t limit = 4096) {
    if (input.length > limit || (input.length && !input.data))
        return false;
    output.assign(input.data ? input.data : "", input.length);
    return output.find('\0') == std::string::npos &&
           (output.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, output.data(),
                                                  static_cast<int>(output.size()), nullptr, 0));
}
bool Key(PulseStringView input, std::string &output) {
    return Text(input, output, 64) && !output.empty() && std::all_of(output.begin(), output.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                      c == '_' || c == '.';
           });
}
bool States(const PulseUiState *input, uint32_t count, std::vector<UiStateEntry> &result) {
    if (count > 64 || (count && !input))
        return false;
    std::set<std::string> keys;
    for (uint32_t i = 0; i < count; ++i) {
        UiStateEntry entry;
        if (!Key(input[i].key, entry.key) || !Text(input[i].value, entry.value) || !keys.insert(entry.key).second)
            return false;
        result.push_back(std::move(entry));
    }
    return true;
}
} // namespace
struct UiAdapter::State : std::enable_shared_from_this<State> {
    HWND owner = nullptr;
    DWORD thread = GetCurrentThreadId();
    bool dark = false, stopped = false, embedded = false;
    D2D1_COLOR_F accent{};
    float scale = 1;
    std::function<bool()> alive;
    std::shared_ptr<DiagnosticsSink> diagnostics;
    ui::ExtensionPanel panel;
    std::unique_ptr<UiDataAdapter> data;
    ModelHost model_host;
    bool context_bound = false;
    std::vector<std::string> context_sources, transfer_sources;
    uint64_t context_revision = 0, summary_revision = 0, transfer_revision = 0;
    void TrackContext(const UiTree& tree) {
        context_bound = false;
        context_sources.clear();
        transfer_sources.clear();
        const auto visit = [this](auto& recurse, const UiNode& node) -> void {
            if (node.binding.starts_with("context.")) context_bound = true;
            if (node.data_source) {
                if (node.data_source->source == "context.transferTask") transfer_sources.push_back(node.id);
                else context_sources.push_back(node.id);
            }
            for (const auto& child : node.children) recurse(recurse, child);
        };
        visit(visit, tree.root);
        if (model_host.revision && !context_sources.empty()) context_revision = model_host.revision();
        if (model_host.summary_revision && context_bound) summary_revision = model_host.summary_revision();
        if (model_host.transfer_revision && !transfer_sources.empty()) transfer_revision = model_host.transfer_revision();
    }
    uint64_t panel_id = 0;
    std::string package_id;
    std::wstring panel_title;
    uint32_t tab_icon_id = 0;
    size_t callbacks = 0;
    std::set<std::string> buttons;
    PulseStatus Fail(PulseStatus status, std::string_view iface, std::string_view op,
                     std::string_view subject, std::string_view field, std::string_view msg) const {
        if (diagnostics) diagnostics->Record(status, iface, op, subject, field, msg);
        return status;
    }
    PulseStatus FailParsed(PulseStatus status, std::string_view iface, std::string_view op,
                           std::string_view formatted, std::string_view default_subject = {}) const {
        if (diagnostics) diagnostics->RecordParsed(status, iface, op, formatted, default_subject);
        return status;
    }
    struct Subscription {
        uint64_t id;
        std::string node;
        PulseUiClickFn callback;
        void *user;
    };
    std::map<uint64_t, Subscription> subscriptions;
    struct StateSubscription {
        std::string key;
        uint32_t sources;
        uint64_t after_revision;
        PulseUiStateChangedFn callback;
        void *user;
    };
    std::map<uint64_t, StateSubscription> state_subscriptions;
    struct MountSubscription {
        PulseUiMountChangedFn callback;
        void *user;
        uint64_t delivered_revision = 0;
    };
    std::map<uint64_t, MountSubscription> mount_subscriptions;
    PanelDropTarget::Ptr drop_target;
    std::function<RECT(uint32_t)> host_bounds;
    std::function<void(bool, int)> host_sidebar;
    PulseUiMountInfo mount_info{sizeof(PulseUiMountInfo), PULSE_UI_MOUNT_WINDOW, 0, 0, 96, 0, 0, 0, 0};
    // Keep the requested dock when size forces a temporary owned window.
    // An explicit WINDOW request (or closing the panel) clears the intent.
    uint32_t requested_dock = PULSE_UI_MOUNT_WINDOW;
    bool mount_dispatching = false;
    static bool IsDockPlacement(uint32_t placement) noexcept {
        return placement == PULSE_UI_MOUNT_SIDEBAR ||
               placement == PULSE_UI_MOUNT_SIDEBAR_RIGHT ||
               placement == PULSE_UI_MOUNT_BOTTOM;
    }
    static int DockOverrideFor(uint32_t placement) noexcept {
        if (placement == PULSE_UI_MOUNT_SIDEBAR_RIGHT) return 0;
        if (placement == PULSE_UI_MOUNT_BOTTOM) return 1;
        return -1;
    }
    uintptr_t OwnerKey() const noexcept { return DockOwnerKeyFromHandle(owner); }
    RECT ContentBoundsForDock(uint32_t placement, size_t tab_count) const {
        if (!host_bounds) return {};
        const RECT outer = host_bounds(placement);
        if (outer.right <= outer.left || outer.bottom <= outer.top) return {};
        if (tab_count < 2) return outer;
        const ui::ExtensionDockRectF outer_f{
            static_cast<float>(outer.left), static_cast<float>(outer.top),
            static_cast<float>(outer.right), static_cast<float>(outer.bottom)};
        const auto geom = ui::ComputeExtensionDockGeometry(outer_f, tab_count, scale);
        if (geom.content.Empty()) return {};
        return {static_cast<LONG>(std::lround(geom.content.left)),
                static_cast<LONG>(std::lround(geom.content.top)),
                static_cast<LONG>(std::lround(geom.content.right)),
                static_cast<LONG>(std::lround(geom.content.bottom))};
    }
    size_t ProjectedDockCount() const {
        auto& dock = DockContainer::Instance();
        const auto key = OwnerKey();
        return dock.PanelCount(key) + (dock.Contains(key, panel_id) ? 0u : 1u);
    }
    bool SlotAvailable(uint32_t placement) const {
        if (placement == PULSE_UI_MOUNT_WINDOW) return true;
        if (IsDockPlacement(placement)) {
            return DockContainer::Instance().CanDock(OwnerKey(), panel_id);
        }
        const auto found = mount_slots.find({owner, placement});
        return found == mount_slots.end() || found->second == this;
    }
    void ReleaseMount(bool keep_sidebar_host = false) {
        const uint32_t previous = mount_info.placement;
        mount_info.placement = PULSE_UI_MOUNT_WINDOW;
        if (IsDockPlacement(previous)) {
            if (!keep_sidebar_host) {
                DockContainer::Instance().Remove(OwnerKey(), panel_id, false);
            }
        } else if (previous != PULSE_UI_MOUNT_WINDOW) {
            const auto found = mount_slots.find({owner, previous});
            if (found != mount_slots.end() && found->second == this) mount_slots.erase(found);
        }
    }
    DockPanelEntry BuildDockEntry(uint32_t placement) {
        DockPanelEntry entry;
        entry.panel_id = panel_id;
        entry.package_id = package_id;
        entry.title = panel_title.empty() ? panel.Title() : panel_title;
        entry.icon_id = tab_icon_id;
        entry.placement = placement;
        entry.dock_override = DockOverrideFor(placement);
        auto weak = weak_from_this();
        const uint64_t expected_id = panel_id;
        entry.callbacks.on_activate = [weak, expected_id](bool tab_strip_hosted, bool dispatch_mount) {
            auto self = weak.lock();
            if (!self || !self->Panel(expected_id) || !IsDockPlacement(self->mount_info.placement)) return;
            self->panel.SetDockTabHosted(tab_strip_hosted);
            const size_t count = DockContainer::Instance().PanelCount(self->OwnerKey());
            const RECT rect = self->ContentBoundsForDock(self->mount_info.placement, count);
            if (rect.right <= rect.left || rect.bottom <= rect.top) {
                self->Mount(PULSE_UI_MOUNT_WINDOW, true, false);
                if (dispatch_mount) self->DispatchMount();
                return;
            }
            self->panel.UpdateDocked(rect, self->dark, self->accent, self->scale);
            self->panel.SetDockedVisible(true);
            self->CaptureMount(dispatch_mount);
            if (dispatch_mount) self->DispatchMount();
        };
        entry.callbacks.on_deactivate = [weak, expected_id]() {
            auto self = weak.lock();
            if (!self || !self->Panel(expected_id)) return;
            self->panel.SetDockedVisible(false);
            self->CaptureMount();
        };
        entry.callbacks.on_layout_changed = [weak, expected_id](bool tab_strip_hosted) {
            auto self = weak.lock();
            if (!self || !self->Panel(expected_id) || !IsDockPlacement(self->mount_info.placement)) return;
            self->panel.SetDockTabHosted(tab_strip_hosted);
            const size_t count = DockContainer::Instance().PanelCount(self->OwnerKey());
            const RECT rect = self->ContentBoundsForDock(self->mount_info.placement, count);
            if (rect.right <= rect.left || rect.bottom <= rect.top) {
                self->Mount(PULSE_UI_MOUNT_WINDOW, true, false);
                return;
            }
            self->panel.UpdateDocked(rect, self->dark, self->accent, self->scale);
            self->CaptureMount();
        };
        entry.callbacks.on_request_close = [weak, expected_id]() {
            auto self = weak.lock();
            if (!self || !self->Panel(expected_id)) return;
            self->Closed();
            self->panel.Close();
        };
        entry.callbacks.on_host_visibility = [weak](bool visible, int dock_override) {
            auto self = weak.lock();
            if (!self || !self->host_sidebar) return;
            self->host_sidebar(visible, dock_override);
        };
        return entry;
    }
    void CaptureMount(bool force = false) {
        if (!panel.IsOpen()) return;
        RECT client{};
        GetClientRect(panel.Hwnd(), &client);
        const HWND focus = GetFocus();
        const float current_scale = panel.DpiScale();
        const auto dip = [current_scale](LONG pixels) { return static_cast<uint32_t>((std::max)(0L,
            static_cast<LONG>(std::lround(static_cast<float>(pixels) / current_scale)))); };
        auto info = mount_info;
        info.width_dip = dip(client.right - client.left);
        info.height_dip = dip(client.bottom - client.top);
        info.dpi = static_cast<uint32_t>(std::lround(current_scale * 96.0f));
        info.dark = dark ? 1u : 0u;
        info.focused = focus == panel.Hwnd() || IsChild(panel.Hwnd(), focus) ? 1u : 0u;
        if (force || info.width_dip != mount_info.width_dip || info.height_dip != mount_info.height_dip ||
            info.dpi != mount_info.dpi || info.dark != mount_info.dark || info.focused != mount_info.focused)
            ++info.revision;
        mount_info = info;
    }
    PulseStatus Mount(uint32_t placement, bool allow_v2, bool remember_request = true) {
        if (embedded) return PULSE_ERROR_UNAVAILABLE;
        const uint32_t max_placement = allow_v2 ? PULSE_UI_MOUNT_BOTTOM : PULSE_UI_MOUNT_WORKSPACE;
        if (placement > max_placement) return PULSE_ERROR_ARGUMENT;
        if (!SlotAvailable(placement)) return PULSE_ERROR_STATE;
        RECT bounds{};
        uint32_t actual = placement;
        size_t projected_dock_count = 0;
        if (placement != PULSE_UI_MOUNT_WINDOW) {
            if (!host_bounds || !host_sidebar) return PULSE_ERROR_UNAVAILABLE;
            if (IsDockPlacement(placement)) {
                projected_dock_count = ProjectedDockCount();
                bounds = ContentBoundsForDock(placement, projected_dock_count);
            } else {
                bounds = host_bounds(placement);
            }
            if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) actual = PULSE_UI_MOUNT_WINDOW;
        }
        const auto previous = mount_info.placement;
        const float move_scale = previous == PULSE_UI_MOUNT_WINDOW && actual == PULSE_UI_MOUNT_WINDOW
            ? panel.DpiScale() : scale;
        const bool want_tab_hosted = IsDockPlacement(actual) && projected_dock_count >= 2;
        const bool prev_tab_hosted = panel.IsDockTabHosted();
        panel.SetDockTabHosted(want_tab_hosted);
        // Release the reservation after the HWND move succeeds. The host
        // callback only changes transient renderer state, never preferences.
        if (!panel.Remount(owner, actual == PULSE_UI_MOUNT_WINDOW ? nullptr : &bounds, dark, accent, move_scale)) {
            panel.SetDockTabHosted(prev_tab_hosted);
            return PULSE_ERROR_STATE;
        }
        const bool staying_docked = IsDockPlacement(previous) && IsDockPlacement(actual);
        ReleaseMount(staying_docked);
        mount_info.placement = actual;
        if (IsDockPlacement(actual)) {
            if (!DockContainer::Instance().DockOrActivate(OwnerKey(), BuildDockEntry(actual), false)) {
                mount_info.placement = PULSE_UI_MOUNT_WINDOW;
                panel.SetDockTabHosted(false);
                panel.Remount(owner, nullptr, dark, accent, scale);
                CaptureMount(true);
                return PULSE_ERROR_STATE;
            }
        } else if (actual != PULSE_UI_MOUNT_WINDOW) {
            mount_slots[{owner, actual}] = this;
            panel.SetDockedVisible(true);
            // Leaving this panel's dock may hide the dock and expand the workspace rectangle.
            if (actual == PULSE_UI_MOUNT_WORKSPACE && IsDockPlacement(previous)) {
                bounds = host_bounds(actual);
                if (bounds.right > bounds.left && bounds.bottom > bounds.top) {
                    panel.UpdateDocked(bounds, dark, accent, scale);
                }
            }
        }
        if (remember_request)
            requested_dock = IsDockPlacement(placement) ? placement : PULSE_UI_MOUNT_WINDOW;
        CaptureMount(previous != actual || placement != actual);
        return PULSE_OK;
    }
    void DispatchMount() {
        if (mount_dispatching || !Panel(panel_id)) return;
        auto lifetime = shared_from_this();
        const auto instance = panel_id;
        const auto info = mount_info;
        std::vector<uint64_t> tokens;
        for (const auto &[id, subscription] : mount_subscriptions) {
            if (subscription.delivered_revision < info.revision) tokens.push_back(id);
        }
        mount_dispatching = true;
        for (const auto token : tokens) {
            if (!Panel(instance) || mount_info.revision != info.revision) break;
            auto found = mount_subscriptions.find(token);
            if (found == mount_subscriptions.end()) continue;
            const auto subscription = found->second;
            found->second.delivered_revision = info.revision;
            ++callbacks;
            try { subscription.callback(subscription.user, instance, &info); } catch (...) {}
            --callbacks;
        }
        mount_dispatching = false;
    }
    uint64_t event_generation = 0;
    void InvalidateStateSubscriptions() {
        ++event_generation;
        state_subscriptions.clear();
    }
    void RefreshStateSubscriptions() {
        // A model update invalidates the in-flight batch, not subscriptions to
        // surviving state keys. Reset the watermark even for an identical tree.
        ++event_generation;
        const auto revision = panel.TreeStateRevision();
        for (auto it = state_subscriptions.begin(); it != state_subscriptions.end();) {
            if (!it->second.key.empty() && !panel.TreeStateValue(it->second.key)) {
                it = state_subscriptions.erase(it);
            } else {
                it->second.after_revision = revision;
                ++it;
            }
        }
    }
    void DispatchState(uint64_t revision, const std::vector<ui::ExtensionStateChange> &changes) {
        auto lifetime = shared_from_this();
        const auto instance = panel_id, epoch = event_generation;
        if (!Panel(instance))
            return;
        std::vector<uint64_t> tokens;
        for (const auto &[id, subscription] : state_subscriptions)
            tokens.push_back(id);
        for (auto token : tokens) {
            if (!Panel(instance) || epoch != event_generation)
                break;
            auto found = state_subscriptions.find(token);
            if (found == state_subscriptions.end())
                continue;
            const auto subscription = found->second;
            std::vector<PulseUiStateChange> selected;
            for (const auto &change : changes) {
                if (change.revision <= subscription.after_revision || !(change.source_mask & subscription.sources) ||
                    (!subscription.key.empty() && subscription.key != change.key))
                    continue;
                selected.push_back({{change.key.data(), static_cast<uint32_t>(change.key.size())},
                                    {change.value.data(), static_cast<uint32_t>(change.value.size())},
                                    change.revision,
                                    change.source_mask,
                                    0});
            }
            if (selected.empty())
                continue;
            const PulseUiStateBatch batch{revision, selected.data(), static_cast<uint32_t>(selected.size()), 0};
            ++callbacks;
            try {
                subscription.callback(subscription.user, instance, &batch);
            } catch (...) {
            }
            --callbacks;
        }
    }
    bool Valid() const { return GetCurrentThreadId() == thread && !stopped && IsWindow(owner) && alive && alive(); }
    bool Panel(uint64_t id) const { return Valid() && id && id == panel_id && panel.IsOpen(); }
    void Closed() {
        if (model_host.reset) model_host.reset();
        context_bound = false;
        context_sources.clear();
        transfer_sources.clear();
        const bool notify_owner = embedded && panel_id != 0;
        drop_target.reset();
        ReleaseMount();
        mount_subscriptions.clear();
        requested_dock = PULSE_UI_MOUNT_WINDOW;
        panel_id = 0;
        panel_title.clear();
        if (data)
            data->ResetBindings();
        subscriptions.clear();
        InvalidateStateSubscriptions();
        buttons.clear();
        if (notify_owner && IsWindow(owner)) InvalidateRect(owner, nullptr, FALSE);
    }
    void Dispatch(const std::string &node) {
        auto lifetime = shared_from_this();
        const std::string stable_node = node;
        if (!Panel(panel_id))
            return;
        const uint64_t instance = panel_id;
        std::vector<uint64_t> tokens;
        for (const auto &[id, subscription] : subscriptions)
            if (subscription.node == stable_node)
                tokens.push_back(id);
        for (uint64_t token : tokens) {
            if (!Panel(instance))
                break;
            auto found = subscriptions.find(token);
            if (found == subscriptions.end())
                continue;
            auto callback = found->second.callback;
            auto user = found->second.user;
            ++callbacks;
            try {
                callback(user, instance, {stable_node.data(), static_cast<uint32_t>(stable_node.size())});
            } catch (...) {
            }
            --callbacks;
        }
    }
    template <class F> static PulseStatus Guard(void *context, F operation) noexcept {
        if (!context)
            return PULSE_ERROR_ARGUMENT;
        try {
            auto state = static_cast<State *>(context)->shared_from_this();
            if (!state->Valid())
                return PULSE_ERROR_STATE;
            return operation(*state);
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }
    static PulseStatus Show(State &self, const std::string &caption, UiTree tree, std::set<std::string> buttons,
                            uint64_t *handle) {
        ui::ExtensionPanelSpec spec;
        spec.content_only = self.embedded;
        self.panel_title = json::Wide(caption);
        spec.title = self.panel_title;
        self.TrackContext(tree);
        spec.tree = std::move(tree);
        auto weak = self.weak_from_this();
        spec.tree_callbacks.on_command = [weak](const std::string &id) {
            if (auto state = weak.lock())
                state->Dispatch(id);
        };
        spec.tree_callbacks.on_state_changed = [weak](uint64_t revision,
                                                      const std::vector<ui::ExtensionStateChange> &changes) {
            if (auto state = weak.lock())
                state->DispatchState(revision, changes);
        };
        spec.tree_callbacks.command_enabled = [weak](const std::string &id) {
            if (auto state = weak.lock())
                return state->Valid() && state->buttons.contains(id);
            return false;
        };
        spec.tree_callbacks.read_binding = [weak](const std::string& key) -> std::optional<std::string> {
            if (auto state = weak.lock(); state && state->Valid() && state->model_host.binding)
                return state->model_host.binding(key);
            return std::nullopt;
        };
        spec.tree_callbacks.request_data = [weak](const ui::UiDataRequest &request, ui::UiDataCompletion completion) {
            if (auto state = weak.lock(); state && state->Valid()) {
                if (request.source.starts_with("context.") && state->model_host.provider)
                    return state->model_host.provider(request, std::move(completion));
                return state->data->Request(request, std::move(completion));
            }
            return ui::UiDataCancel{};
        };
        spec.on_closed = [weak] {
            if (auto state = weak.lock())
                state->Closed();
        };
        self.buttons = std::move(buttons);
        const RECT initial_bounds{0, 0, 1, 1};
        const bool shown = self.embedded
            ? self.panel.ShowDocked(self.owner, initial_bounds, std::move(spec), self.dark, self.accent, self.scale, false)
            : self.panel.Show(self.owner, std::move(spec), self.dark, self.accent, self.scale);
        if (!shown) {
            self.Closed();
            return PULSE_ERROR_INITIALIZATION;
        }
        self.panel_id = ++next_identity;
        self.CaptureMount(true);
        *handle = self.panel_id;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL CreateModel(void *context, PulseStringView title, const PulseUiModelTree *input,
                                              uint64_t *handle) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!handle)
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "create", "", "handle",
                                 "output panel handle pointer is null");
            *handle = 0;
            if (self.panel.IsOpen())
                return self.Fail(PULSE_ERROR_STATE, PULSE_UI_MODEL_INTERFACE, "create", "", "",
                                 "a panel is already open for this session");
            std::string caption, error;
            UiTree tree;
            std::set<std::string> commands;
            if (!Text(title, caption, 128) || caption.empty())
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "create", "", "title",
                                 "title must be 1..128 valid UTF-8 bytes");
            const auto status = ConvertUiModel(input, tree, commands, error, self.model_host.permissions);
            if (status != PULSE_OK)
                return self.FailParsed(status, PULSE_UI_MODEL_INTERFACE, "create", error, "model");
            const auto shown = Show(self, caption, std::move(tree), std::move(commands), handle);
            if (shown != PULSE_OK)
                return self.Fail(shown, PULSE_UI_MODEL_INTERFACE, "create", "", "", "failed to create panel window");
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL UpdateModel(void *context, uint64_t panel, const PulseUiModelTree *input) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel))
                return self.Fail(PULSE_ERROR_STATE, PULSE_UI_MODEL_INTERFACE, "update", "", "panel",
                                 "panel is not open");
            std::string error;
            UiTree tree;
            std::set<std::string> commands;
            const auto status = ConvertUiModel(input, tree, commands, error, self.model_host.permissions);
            if (status != PULSE_OK)
                return self.FailParsed(status, PULSE_UI_MODEL_INTERFACE, "update", error, "model");
            const bool updated = [&] { PauseData pause(*self.data); return self.panel.UpdateTree(tree); }();
            if (!updated)
                return self.Fail(PULSE_ERROR_STATE, PULSE_UI_MODEL_INTERFACE, "update", "", "model",
                                 "panel rejected tree update (incompatible stateful control identity)");
            self.data->ResetBindings();
            if (self.model_host.reset) self.model_host.reset();
            self.TrackContext(tree);
            // A replaced model must observe the current transfer itself before
            // it can cancel anything, even when it recycles the old node id.
            for (const auto& id : self.transfer_sources)
                self.panel.RequestTreeData(id, "refresh");
            self.RefreshStateSubscriptions();
            self.buttons = std::move(commands);
            std::erase_if(self.subscriptions,
                          [&](const auto &entry) { return !self.buttons.contains(entry.second.node); });
            self.panel.RefreshEnabled();
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL Set(void *context, uint64_t panel, const PulseUiState *entries, uint32_t count) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel))
                return self.Fail(PULSE_ERROR_STATE, PULSE_UI_MODEL_INTERFACE, "set_states", "", "panel",
                                 "panel is not open");
            std::vector<UiStateEntry> changes;
            if (!States(entries, count, changes))
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "set_states", "", "states",
                                 "invalid state key/value or duplicate key");
            if (!self.panel.SetTreeStates(changes))
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "set_states", "", "states",
                                 "undeclared state key or value violates bound control constraints");
            if (self.embedded && self.owner && IsWindow(self.owner))
                InvalidateRect(self.owner, nullptr, FALSE);
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL Get(void *context, uint64_t panel, PulseStringView input, char *buffer,
                                      uint32_t capacity, uint32_t *needed) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel))
                return self.Fail(PULSE_ERROR_STATE, PULSE_UI_MODEL_INTERFACE, "get_state", "", "panel",
                                 "panel is not open");
            std::string key;
            if (!needed || !Key(input, key) || (!buffer && capacity))
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "get_state", "", "key",
                                 "invalid state key or output buffer arguments");
            auto value = self.panel.TreeStateValue(key);
            if (!value)
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "get_state", key, "key",
                                 "state key is not declared in model");
            *needed = static_cast<uint32_t>(value->size());
            if (!buffer && !capacity)
                return PULSE_OK;
            if (capacity < value->size())
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "get_state", key, "capacity",
                                 "buffer capacity is smaller than state value length");
            if (!value->empty())
                std::memcpy(buffer, value->data(), value->size());
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL Subscribe(void *context, uint64_t panel, PulseStringView input,
                                            PulseUiClickFn callback, void *user, uint64_t *token) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel))
                return self.Fail(PULSE_ERROR_STATE, PULSE_UI_MODEL_INTERFACE, "subscribe_click", "", "panel",
                                 "panel is not open");
            std::string node;
            if (!token || !callback || !Key(input, node))
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "subscribe_click", "", "command",
                                 "invalid callback, token pointer, or command identifier");
            if (!self.buttons.contains(node))
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "subscribe_click", node, "command",
                                 "command is not declared in model.commands");
            if (self.subscriptions.size() + self.state_subscriptions.size() >= 256)
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_MODEL_INTERFACE, "subscribe_click", node, "",
                                 "panel subscription limit (256) reached");
            const auto id = ++next_identity;
            self.subscriptions.emplace(id, Subscription{id, node, callback, user});
            *token = id;
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL SubscribeState(void *context, uint64_t panel, PulseStringView input, uint32_t sources,
                                                 PulseUiStateChangedFn callback, void *user, uint64_t *token) {
        if (token)
            *token = 0;
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel))
                return self.Fail(PULSE_ERROR_STATE, PULSE_UI_EVENTS_INTERFACE_NAME, "subscribe_state", "", "panel",
                                 "panel is not open");
            std::string key;
            if (!token || !callback || !sources || (sources & ~static_cast<uint32_t>(PULSE_UI_STATE_ALL)) ||
                !Text(input, key, 64) || (!key.empty() && (!Key(input, key) || !self.panel.TreeStateValue(key))) ||
                self.subscriptions.size() + self.state_subscriptions.size() >= 256)
                return self.Fail(PULSE_ERROR_ARGUMENT, PULSE_UI_EVENTS_INTERFACE_NAME, "subscribe_state", key, "key",
                                 "invalid state key, source mask, callback, or subscription limit reached");
            const auto id = ++next_identity;
            self.state_subscriptions.emplace(
                id, StateSubscription{key, sources, self.panel.TreeStateRevision(), callback, user});
            *token = id;
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL Unsubscribe(void *context, uint64_t token) {
        return Guard(context, [&](State &self) -> PulseStatus {
            const bool removed = self.subscriptions.erase(token) != 0;
            const bool state_removed = self.state_subscriptions.erase(token) != 0;
            return (self.mount_subscriptions.erase(token) || state_removed || removed) ? PULSE_OK : PULSE_ERROR_STATE;
        });
    }
    static PulseStatus PULSE_CALL MountSetV1(void *context, uint64_t panel, uint32_t placement) {
        return Guard(context, [&](State &self) -> PulseStatus {
            return self.Panel(panel) ? self.Mount(placement, false) : PULSE_ERROR_STATE;
        });
    }
    static PulseStatus PULSE_CALL MountSetV2(void *context, uint64_t panel, uint32_t placement) {
        return Guard(context, [&](State &self) -> PulseStatus {
            return self.Panel(panel) ? self.Mount(placement, true) : PULSE_ERROR_STATE;
        });
    }
    static PulseStatus PULSE_CALL MountSupportedPlacements(void *context, uint32_t *out_mask) {
        if (out_mask) *out_mask = 0;
        return Guard(context, [&](State &) -> PulseStatus {
            if (!out_mask) return PULSE_ERROR_ARGUMENT;
            *out_mask = (1u << PULSE_UI_MOUNT_WINDOW) |
                        (1u << PULSE_UI_MOUNT_SIDEBAR) |
                        (1u << PULSE_UI_MOUNT_WORKSPACE) |
                        (1u << PULSE_UI_MOUNT_SIDEBAR_RIGHT) |
                        (1u << PULSE_UI_MOUNT_BOTTOM);
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL MountGet(void *context, uint64_t panel, PulseUiMountInfo *info) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel)) return PULSE_ERROR_STATE;
            if (!info || info->size != sizeof(*info)) return PULSE_ERROR_ARGUMENT;
            self.CaptureMount();
            *info = self.mount_info;
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL MountSubscribe(void *context, uint64_t panel, PulseUiMountChangedFn callback,
                                                void *user, uint64_t *token) {
        if (token) *token = 0;
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel)) return PULSE_ERROR_STATE;
            if (!token || !callback) return PULSE_ERROR_ARGUMENT;
            if (self.mount_subscriptions.size() >= 16) return PULSE_ERROR_STATE;
            const auto id = ++next_identity;
            self.mount_subscriptions.emplace(id, MountSubscription{callback, user, 0});
            *token = id;
            return PULSE_OK;
        });
    }
    static PulseStatus PULSE_CALL MountUnsubscribe(void *context, uint64_t token) {
        return Guard(context, [&](State &self) -> PulseStatus {
            return self.mount_subscriptions.erase(token) ? PULSE_OK : PULSE_ERROR_STATE;
        });
    }
    PanelScale ScaleFor(uint64_t id) {
        return [weak = weak_from_this(), id] {
            const auto self = weak.lock();
            return self && self->Panel(id) ? self->panel.DpiScale() : 0.0f;
        };
    }
    static PulseStatus PULSE_CALL MountGetBounds(void *context, uint64_t panel, PulseUiPanelBounds *bounds) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel)) return PULSE_ERROR_STATE;
            if (self.embedded) return PULSE_ERROR_UNAVAILABLE;
            return GetPanelBounds(self.panel.Hwnd(), self.panel.DpiScale(), bounds);
        });
    }
    static PulseStatus PULSE_CALL MountSetWindowBounds(void *context, uint64_t panel, const PulseUiPanelBounds *bounds) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel)) return PULSE_ERROR_STATE;
            if (self.embedded) return PULSE_ERROR_UNAVAILABLE;
            if (self.mount_info.placement != PULSE_UI_MOUNT_WINDOW) return PULSE_ERROR_STATE;
            const auto result = SetPanelWindowBounds(self.panel.Hwnd(), self.ScaleFor(panel), bounds);
            if (result == PULSE_OK) self.CaptureMount();
            return result;
        });
    }
    static PulseStatus PULSE_CALL MountActivate(void *context, uint64_t panel) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel)) return PULSE_ERROR_STATE;
            if (self.embedded) return PULSE_ERROR_UNAVAILABLE;
            const HWND foreground = GetForegroundWindow();
            if (!foreground || GetAncestor(foreground, GA_ROOTOWNER) != GetAncestor(self.owner, GA_ROOTOWNER))
                return PULSE_ERROR_STATE;
            if (IsDockPlacement(self.mount_info.placement) &&
                !DockContainer::Instance().ActivatePanel(self.OwnerKey(), panel)) return PULSE_ERROR_STATE;
            if (!self.Panel(panel) || !self.panel.IsVisible()) return PULSE_ERROR_STATE;
            const HWND window = self.panel.Hwnd();
            const HWND root = GetAncestor(window, GA_ROOT);
            if (!IsWindowEnabled(root) || IsIconic(root)) return PULSE_ERROR_STATE;
            if (GetActiveWindow() != root) SetActiveWindow(root);
            if (!self.Panel(panel) || GetActiveWindow() != root) return PULSE_ERROR_STATE;
            if (!IsChild(window, GetFocus())) SetFocus(window);
            if (!self.Panel(panel)) return PULSE_ERROR_STATE;
            self.CaptureMount();
            return self.mount_info.focused ? PULSE_OK : PULSE_ERROR_STATE;
        });
    }
    static PulseStatus PULSE_CALL RegisterDropTarget(void *context, uint64_t panel, const PulseUiDropRegion *region,
                                                     PulseUiDropFn callback, void *user, uint64_t *token) {
        if (token) *token = 0;
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel)) return PULSE_ERROR_STATE;
            if (self.embedded) return PULSE_ERROR_UNAVAILABLE;
            if (!callback || !token) return PULSE_ERROR_ARGUMENT;
            const auto listener = [weak = self.weak_from_this(), panel, callback, user](
                                       const PulseUiDropEvent &event) -> uint32_t {
                const auto state = weak.lock();
                if (!state || !state->Panel(panel)) return PULSE_UI_DROP_NONE;
                ++state->callbacks;
                uint32_t effect = PULSE_UI_DROP_NONE;
                try { effect = callback(user, panel, &event); } catch (...) {}
                --state->callbacks;
                return effect;
            };
            const uint64_t id = ++next_identity;
            const auto result = PanelDropTarget::Register(self.drop_target, self.panel.Hwnd(), self.ScaleFor(panel),
                                                          id, region, listener);
            if (result == PULSE_OK) *token = id;
            return result;
        });
    }
    static PulseStatus PULSE_CALL UnregisterDropTarget(void *context, uint64_t token) {
        return Guard(context, [&](State &self) { return PanelDropTarget::Unregister(self.drop_target, token); });
    }
    static PulseStatus PULSE_CALL Close(void *context, uint64_t panel) {
        return Guard(context, [&](State &self) -> PulseStatus {
            if (!self.Panel(panel))
                return PULSE_ERROR_STATE;
            self.Closed();
            self.panel.Close();
            return PULSE_OK;
        });
    }
};
UiAdapter::UiAdapter(HWND owner, bool dark, D2D1_COLOR_F accent, float scale, std::function<bool()> alive)
    : state_(std::make_shared<State>()) {
    state_->owner = owner;
    state_->dark = dark;
    state_->accent = accent;
    state_->scale = scale;
    state_->alive = std::move(alive);
    const auto weak = std::weak_ptr<State>(state_);
    UiDataBackend backend;
    backend.alive = [weak] { auto self = weak.lock(); return self && self->Valid(); };
    backend.valid = [weak](uint64_t panel) { auto self = weak.lock(); return self && self->Panel(panel); };
    backend.node = [weak](const std::string &id) -> std::optional<UiNode> {
        auto self = weak.lock(); return self ? self->panel.TreeDataNode(id) : std::nullopt;
    };
    backend.state = [weak](const std::string &key) -> std::optional<std::string> {
        auto self = weak.lock(); return self ? self->panel.TreeStateValue(key) : std::nullopt;
    };
    backend.commands = [weak] { auto self = weak.lock(); return self ? self->buttons : std::set<std::string>{}; };
    backend.bind = [weak](const std::string &id, const std::optional<UiDataSource> &source) {
        auto self = weak.lock(); return self && self->panel.BindTreeData(id, source);
    };
    backend.request = [weak](const std::string &id, const std::string &operation) {
        auto self = weak.lock(); return self && self->panel.RequestTreeData(id, operation);
    };
    state_->data = std::make_unique<UiDataAdapter>(std::move(backend));
}
UiAdapter::~UiAdapter() { Stop(); }
void UiAdapter::SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink) {
    if (state_) state_->diagnostics = std::move(sink);
}
void UiAdapter::SetModelHost(ModelHost host) { state_->model_host = std::move(host); }
bool UiAdapter::HasModelContext() const noexcept {
    return state_->panel.IsOpen() && (state_->context_bound || !state_->context_sources.empty() || !state_->transfer_sources.empty());
}
void UiAdapter::RefreshModelContext() {
    auto self = state_;
    if (!HasModelContext() || !self->Valid() || !self->model_host.revision) return;
    if (self->context_bound && self->model_host.summary_revision) {
        const auto revision = self->model_host.summary_revision();
        if (revision != self->summary_revision) {
            self->summary_revision = revision;
            self->panel.RefreshFields();
        }
    }
    const auto refresh = [&](const auto& revision, auto& seen, const auto& ids) {
        if (!revision || ids.empty()) return;
        const auto current = revision();
        if (current == seen) return;
        seen = current;
        const auto sources = ids;
        for (const auto& id : sources) {
            if (!self->Valid() || !self->panel.IsOpen()) break;
            self->panel.RequestTreeData(id, "refresh");
        }
    };
    refresh(self->model_host.revision, self->context_revision, self->context_sources);
    refresh(self->model_host.transfer_revision, self->transfer_revision, self->transfer_sources);
}
void UiAdapter::SetPackageId(std::string package_id) {
    if (state_) state_->package_id = std::move(package_id);
}
void UiAdapter::SetTabIcon(uint32_t icon_id) {
    if (!state_) return;
    state_->tab_icon_id = icon_id;
    if (state_->Panel(state_->panel_id) && State::IsDockPlacement(state_->mount_info.placement)) {
        DockContainer::Instance().UpdateIcon(state_->OwnerKey(), state_->panel_id, icon_id);
    }
}
PulseStatus UiAdapter::QueryEvents(uint32_t version, void *table, uint32_t size) {
    if (version != PULSE_UI_EVENTS_VERSION_1 || size != sizeof(PulseUiEventsV1) || !table)
        return PULSE_ERROR_ABI;
    if (!state_->Valid())
        return PULSE_ERROR_STATE;
    const PulseUiEventsV1 value{sizeof(PulseUiEventsV1), PULSE_UI_EVENTS_VERSION_1, state_.get(), State::SubscribeState,
                                State::Unsubscribe};
    std::memcpy(table, &value, sizeof(value));
    return PULSE_OK;
}
PulseStatus UiAdapter::QueryModel(uint32_t version, void *table, uint32_t size) {
    if (version != PULSE_UI_MODEL_VERSION || size != sizeof(PulseUiModelV1) || !table)
        return PULSE_ERROR_ABI;
    if (!state_->Valid())
        return PULSE_ERROR_STATE;
    PulseUiModelV1 value{sizeof(PulseUiModelV1), PULSE_UI_MODEL_VERSION, state_.get(),
                         State::CreateModel,     State::UpdateModel,     State::Subscribe,
                         State::Set, State::Get, State::Unsubscribe, State::Close};
    std::memcpy(table, &value, sizeof(value));
    return PULSE_OK;
}
PulseStatus UiAdapter::QueryData(uint32_t version, void *table, uint32_t size) {
    if (!state_->Valid())
        return PULSE_ERROR_STATE;
    return state_->data->Query(version, table, size);
}
PulseStatus UiAdapter::QueryMount(uint32_t version, void *table, uint32_t size) {
    if (!table) return PULSE_ERROR_ABI;
    if (version == PULSE_UI_MOUNT_VERSION_1) {
        if (size != sizeof(PulseUiMountV1)) return PULSE_ERROR_ABI;
        if (!state_->Valid()) return PULSE_ERROR_STATE;
        const PulseUiMountV1 value{sizeof(PulseUiMountV1), PULSE_UI_MOUNT_VERSION_1, state_.get(),
            State::MountSetV1, State::MountGet, State::MountSubscribe, State::MountUnsubscribe};
        std::memcpy(table, &value, sizeof(value));
        return PULSE_OK;
    }
    if (version == PULSE_UI_MOUNT_VERSION_2) {
        if (size != sizeof(PulseUiMountV2)) return PULSE_ERROR_ABI;
        if (!state_->Valid()) return PULSE_ERROR_STATE;
        const PulseUiMountV2 value{sizeof(PulseUiMountV2), PULSE_UI_MOUNT_VERSION_2, state_.get(),
            State::MountSetV2, State::MountGet, State::MountSubscribe, State::MountUnsubscribe,
            State::MountSupportedPlacements};
        std::memcpy(table, &value, sizeof(value));
        return PULSE_OK;
    }
    if (version == PULSE_UI_MOUNT_VERSION_3) {
        if (size != sizeof(PulseUiMountV3)) return PULSE_ERROR_ABI;
        if (!state_->Valid()) return PULSE_ERROR_STATE;
        const PulseUiMountV3 value{sizeof(PulseUiMountV3), PULSE_UI_MOUNT_VERSION_3, state_.get(),
            State::MountSetV2, State::MountGet, State::MountSubscribe, State::MountUnsubscribe,
            State::MountSupportedPlacements, State::MountGetBounds, State::MountSetWindowBounds,
            State::MountActivate, State::RegisterDropTarget, State::UnregisterDropTarget};
        std::memcpy(table, &value, sizeof(value));
        return PULSE_OK;
    }
    return PULSE_ERROR_ABI;
}
void UiAdapter::SyncHostLayout(HWND owner, bool dark, D2D1_COLOR_F accent, float scale,
                              std::function<RECT(uint32_t)> bounds, std::function<void(bool, int)> sidebar) {
    const auto state = state_;
    if (owner != state->owner || !state->Valid() || !std::isfinite(scale) || scale <= 0) return;
    state->host_bounds = std::move(bounds);
    state->host_sidebar = std::move(sidebar);
    state->dark = dark;
    state->accent = accent;
    state->scale = std::clamp(scale, 0.75f, 4.0f);
    if (!state->Panel(state->panel_id)) return;
    const float appearance_scale = state->mount_info.placement == PULSE_UI_MOUNT_WINDOW
        ? state->panel.DpiScale() : state->scale;
    state->panel.UpdateAppearance(state->dark, state->accent, appearance_scale);
    if (State::IsDockPlacement(state->mount_info.placement)) {
        const size_t count = DockContainer::Instance().PanelCount(state->OwnerKey());
        state->panel.SetDockTabHosted(count >= 2);
        const auto rect = state->ContentBoundsForDock(state->mount_info.placement, count);
        if (rect.right <= rect.left || rect.bottom <= rect.top) state->Mount(PULSE_UI_MOUNT_WINDOW, true, false);
        else state->panel.UpdateDocked(rect, state->dark, state->accent, state->scale);
    } else if (state->mount_info.placement != PULSE_UI_MOUNT_WINDOW) {
        const auto rect = state->host_bounds(state->mount_info.placement);
        if (rect.right <= rect.left || rect.bottom <= rect.top) state->Mount(PULSE_UI_MOUNT_WINDOW, true, false);
        else state->panel.UpdateDocked(rect, state->dark, state->accent, state->scale);
    } else if (State::IsDockPlacement(state->requested_dock) && state->SlotAvailable(state->requested_dock)) {
        const auto rect = state->ContentBoundsForDock(state->requested_dock, state->ProjectedDockCount());
        if (rect.right > rect.left && rect.bottom > rect.top)
            state->Mount(state->requested_dock, true, false);
    }
    state->CaptureMount();
    state->DispatchMount();
}
bool UiAdapter::IsSidebar() const {
    return state_->Panel(state_->panel_id) && State::IsDockPlacement(state_->mount_info.placement);
}
bool UiAdapter::IsActiveDockTab() const {
    return IsSidebar() && DockContainer::Instance().IsActive(state_->OwnerKey(), state_->panel_id);
}
bool UiAdapter::ActivateInDock() {
    return IsSidebar() && DockContainer::Instance().ActivatePanel(state_->OwnerKey(), state_->panel_id);
}
bool UiAdapter::IsWorkspace() const {
    return state_->Panel(state_->panel_id) && state_->mount_info.placement == PULSE_UI_MOUNT_WORKSPACE;
}
bool UiAdapter::SidebarOccupied(HWND owner) {
    return DockContainer::Instance().Occupied(DockOwnerKeyFromHandle(owner));
}
void UiAdapter::SetLegacySidebar(HWND owner, bool occupied) {
    DockContainer::Instance().SetLegacySidebar(DockOwnerKeyFromHandle(owner), occupied);
}
ui::ExtensionDockView UiAdapter::DockView(HWND owner) {
    return DockContainer::Instance().View(DockOwnerKeyFromHandle(owner));
}
bool UiAdapter::ActivateDockTab(HWND owner, size_t index) {
    return DockContainer::Instance().ActivateTab(DockOwnerKeyFromHandle(owner), index);
}
bool UiAdapter::CloseDockTab(HWND owner, size_t index) {
    return DockContainer::Instance().CloseTab(DockOwnerKeyFromHandle(owner), index);
}
bool UiAdapter::Embed() {
    if (GetCurrentThreadId() != state_->thread || state_->stopped || state_->panel.IsOpen()) return false;
    state_->embedded = true; return true;
}
bool UiAdapter::ShowEmbedded(RECT bounds, bool dark, D2D1_COLOR_F accent, float scale, const ui::EmbeddedSurface& surface) {
    const auto self = state_;
    if (!self->embedded || !self->Panel(self->panel_id) || bounds.right <= bounds.left || bounds.bottom <= bounds.top ||
        !std::isfinite(scale) || scale <= 0) return false;
    self->dark = dark; self->accent = accent; self->scale = std::clamp(scale, 0.75f, 4.0f);
    self->panel.SetEmbeddedSurface(surface);
    self->panel.UpdateDocked(bounds, dark, accent, self->scale);
    if (!(GetWindowLongPtrW(self->panel.Hwnd(), GWL_STYLE) & WS_VISIBLE)) ShowWindow(self->panel.Hwnd(), SW_SHOWNOACTIVATE);
    self->CaptureMount(); return true;
}
bool UiAdapter::MountEmbedded(RECT bounds, bool dark, D2D1_COLOR_F accent, float scale, const ui::EmbeddedSurface& surface) {
    const auto self = state_;
    if (!self->embedded || GetCurrentThreadId() != self->thread || !self->Panel(self->panel_id) ||
        bounds.right <= bounds.left || bounds.bottom <= bounds.top || !std::isfinite(scale) || scale <= 0) return false;
    self->dark = dark; self->accent = accent; self->scale = std::clamp(scale, 0.75f, 4.0f);
    self->panel.SetEmbeddedSurface(surface);
    return self->panel.MountDocked(bounds, dark, accent, self->scale);
}
void UiAdapter::SetEmbeddedSurface(const ui::EmbeddedSurface& surface) {
    if (state_->embedded && GetCurrentThreadId() == state_->thread && state_->panel.IsOpen())
        state_->panel.SetEmbeddedSurface(surface);
}
bool UiAdapter::IsEmbeddedScrolling() const noexcept {
    return state_->embedded && GetCurrentThreadId() == state_->thread &&
           state_->panel.IsOpen() && state_->panel.IsTreeScrolling();
}
void UiAdapter::ParkEmbedded() {
    if (state_->embedded && GetCurrentThreadId() == state_->thread && state_->panel.IsOpen()) state_->panel.ParkDocked();
}
void UiAdapter::HideEmbedded() {
    if (state_->embedded && GetCurrentThreadId() == state_->thread && state_->panel.IsOpen() &&
        (GetWindowLongPtrW(state_->panel.Hwnd(), GWL_STYLE) & WS_VISIBLE)) ShowWindow(state_->panel.Hwnd(), SW_HIDE);
}
bool UiAdapter::HasPanel(uint64_t id) const { return state_->Panel(id); }
std::optional<std::string> UiAdapter::EmbeddedState(const std::string &key) const {
    if (!state_->Panel(state_->panel_id)) return std::nullopt;
    return state_->panel.TreeStateValue(key);
}
bool UiAdapter::CommitEmbeddedState(const std::string &key, const std::string &value) {
    return state_->Panel(state_->panel_id) && state_->panel.CommitTreeUserState(key, value);
}
bool UiAdapter::ClickEmbedded(const std::string &node) {
    if (!state_->Panel(state_->panel_id)) return false;
    state_->Dispatch(node);
    return true;
}
void UiAdapter::Stop() {
    if (state_) {
        state_->stopped = true;
        state_->data->Stop();
        state_->Closed();
        state_->panel.Close();
    }
}
bool UiAdapter::InCallback() const { return state_->callbacks != 0 || state_->data->InCallback(); }
HWND UiAdapter::NodeWindow(const std::string &id) const { return state_->panel.TreeNodeWindow(id); }
HWND UiAdapter::Window() const { return state_->panel.Hwnd(); }
std::optional<UiNode> UiAdapter::DataNode(const std::string &id) const { return state_->panel.TreeDataNode(id); }
bool UiAdapter::Snapshot(const std::wstring &path, bool dark, float scale, const std::string &reveal) {
    return state_->panel.SaveDebugSnapshot(path.c_str(), dark, scale, reveal);
}
bool UiAdapter::SnapshotCurrent(const std::wstring &path) {
    return state_->Panel(state_->panel_id) && state_->panel.SaveCurrentFrame(path.c_str());
}
PulseUiMountInfo UiAdapter::MountInfo() const {
    if (state_->Panel(state_->panel_id)) state_->CaptureMount();
    return state_->mount_info;
}
} // namespace pulse::extensions::native
