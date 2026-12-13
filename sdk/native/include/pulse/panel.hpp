#pragma once
#include "client.hpp"

namespace pulse::sdk {

// Query with PanelClient::TryQuery(HostApi()) in an App. Mounting and
// subscriptions also work on V1/V2 hosts. Drop registrations are UI-thread
// objects and must be destroyed before their host context.
class PanelClient final : public UiMountClient {
    PulseUiMountV3 v3_{};

public:
    using DropHandler = std::function<uint32_t(uint64_t panel, const PulseUiDropEvent& event)>;

    class DropTarget {
        struct Slot : std::enable_shared_from_this<Slot> {
            DropHandler handler;
            static uint32_t PULSE_CALL Invoke(void* user, uint64_t panel, const PulseUiDropEvent* event) noexcept {
                try {
                    if (!user || !event || event->size != sizeof(*event)) return PULSE_UI_DROP_NONE;
                    const auto keep_alive = static_cast<Slot*>(user)->shared_from_this();
                    return keep_alive->handler(panel, *event);
                } catch (...) {
                    return PULSE_UI_DROP_NONE;
                }
            }
        };
        PulseUiMountV3 api_{};
        uint64_t token_ = 0;
        std::shared_ptr<Slot> slot_;
        friend class PanelClient;

    public:
        DropTarget() = default;
        ~DropTarget() { Reset(); }
        DropTarget(const DropTarget&) = delete;
        DropTarget& operator=(const DropTarget&) = delete;
        DropTarget(DropTarget&& other) noexcept { *this = std::move(other); }
        DropTarget& operator=(DropTarget&& other) noexcept {
            if (this != &other) {
                Reset();
                api_ = std::exchange(other.api_, {});
                token_ = std::exchange(other.token_, 0);
                slot_ = std::move(other.slot_);
            }
            return *this;
        }
        uint64_t Id() const noexcept { return token_; }
        void Reset() noexcept {
            const auto token = std::exchange(token_, 0);
            if (token) (void)api_.unregister_drop_target(api_.context, token);
            slot_.reset();
            api_ = {};
        }
    };

    PulseStatus Attach(const Host& host) noexcept {
        *this = {};
        PulseUiMountV3 api{};
        const auto status = host.Query(PULSE_UI_MOUNT_INTERFACE, PULSE_UI_MOUNT_VERSION_3, api);
        if (status != PULSE_OK) return UiMountClient::Attach(host);
        if (api.size != sizeof(api) || api.version != PULSE_UI_MOUNT_VERSION_3 ||
            !api.set || !api.get || !api.subscribe || !api.unsubscribe || !api.supported_placements ||
            !api.get_bounds || !api.set_window_bounds || !api.activate ||
            !api.register_drop_target || !api.unregister_drop_target) return PULSE_ERROR_ABI;
        static_cast<UiMountClient&>(*this) = UiMountClient(PulseUiMountV2{
            sizeof(PulseUiMountV2), PULSE_UI_MOUNT_VERSION_2, api.context, api.set, api.get,
            api.subscribe, api.unsubscribe, api.supported_placements});
        v3_ = api;
        return PULSE_OK;
    }
    PulseStatus Init(const Host& host) noexcept { return Attach(host); }
    static std::optional<PanelClient> TryQuery(const Host& host) noexcept {
        PanelClient client;
        if (client.Attach(host) == PULSE_OK) return client;
        return std::nullopt;
    }
    bool SupportsV3() const noexcept { return v3_.version == PULSE_UI_MOUNT_VERSION_3; }
    const PulseUiMountV3& TableV3() const noexcept { return v3_; }

    PulseStatus GetBounds(uint64_t panel, PulseUiPanelBounds& bounds) const noexcept {
        bounds = {};
        bounds.size = sizeof(bounds);
        if (!SupportsV3()) return PULSE_ERROR_UNAVAILABLE;
        return v3_.get_bounds(v3_.context, panel, &bounds);
    }
    PulseStatus SetWindowBounds(uint64_t panel, PulseUiPanelBounds bounds) const noexcept {
        if (!SupportsV3()) return PULSE_ERROR_UNAVAILABLE;
        bounds.size = sizeof(bounds);
        return v3_.set_window_bounds(v3_.context, panel, &bounds);
    }
    PulseStatus Activate(uint64_t panel) const noexcept {
        if (!SupportsV3()) return PULSE_ERROR_UNAVAILABLE;
        return v3_.activate(v3_.context, panel);
    }
    PulseStatus RegisterDropTarget(uint64_t panel, DropHandler handler, DropTarget& target,
                                   std::optional<PulseUiDropRegion> region = std::nullopt) const {
        if (!SupportsV3()) return PULSE_ERROR_UNAVAILABLE;
        if (!handler) return PULSE_ERROR_ARGUMENT;
        if (region) region->size = sizeof(*region);
        auto slot = std::make_shared<DropTarget::Slot>();
        slot->handler = std::move(handler);
        uint64_t token = 0;
        const auto status = v3_.register_drop_target(v3_.context, panel, region ? &*region : nullptr,
                                                     DropTarget::Slot::Invoke, slot.get(), &token);
        if (status != PULSE_OK) return status;
        if (!token) return PULSE_ERROR_ABI;
        target.Reset();
        target.api_ = v3_;
        target.token_ = token;
        target.slot_ = std::move(slot);
        return PULSE_OK;
    }
};

} // namespace pulse::sdk
