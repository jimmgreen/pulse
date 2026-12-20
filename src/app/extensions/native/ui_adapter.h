#pragma once
#include "../../../../sdk/native/include/pulse/ui.h"
#include "../../../../sdk/native/include/pulse/ui_events.h"
#include "../../../../sdk/native/include/pulse/ui_mount.h"
#include <d2d1.h>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <windows.h>
#include "../ui_tree.h"
#include "ui_model.h"
#include "../../../ui/extension_data_controller.h"
#include "../../../ui/extension_dock_types.h"
#include "../../../ui/embedded_surface.h"
#include <optional>
namespace pulse::extensions::native {
class DiagnosticsSink;
class UiAdapter {
  public:
    UiAdapter(HWND owner, bool dark, D2D1_COLOR_F accent, float scale, std::function<bool()> alive);
    ~UiAdapter();
    UiAdapter(const UiAdapter &) = delete;
    UiAdapter &operator=(const UiAdapter &) = delete;
    void SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink);
    void SetPackageId(std::string package_id);
    void SetTabIcon(uint32_t icon_id);
    struct ModelHost {
        UiModelCapabilities permissions;
        std::function<std::optional<std::string>(const std::string&)> binding;
        ui::UiDataProvider provider;
        std::function<uint64_t()> revision, summary_revision, transfer_revision;
        std::function<void()> reset;
    };
    void SetModelHost(ModelHost host);
    void RefreshModelContext();
    bool HasModelContext() const noexcept;
    PulseStatus QueryModel(uint32_t version, void *table, uint32_t size);
    PulseStatus QueryEvents(uint32_t version, void *table, uint32_t size);
    PulseStatus QueryData(uint32_t version, void *table, uint32_t size);
    PulseStatus QueryMount(uint32_t version, void *table, uint32_t size);
    // The dependent host calls keep standalone UI adapter users independent of
    // the full renderer. The AppState caller installs this before activation.
    template <class Host> void SyncHost(Host &host, std::function<void()> layout_changed = {}) {
        const HWND owner = host.hwnd;
        auto bounds = [target = &host, owner](uint32_t placement) -> RECT {
            if (!IsWindow(owner)) return {};
            const float width = static_cast<float>(target->compositor.Width());
            const float height = static_cast<float>(target->compositor.Height());
            const auto dock_rect = [&](int dock_override) -> D2D1_RECT_F {
                if constexpr (requires { target->renderer.ExtensionDockRectFor(width, height, dock_override); }) {
                    return target->renderer.ExtensionDockRectFor(width, height, dock_override);
                } else {
                    (void)dock_override;
                    return target->renderer.ExtensionDockRect(width, height);
                }
            };
            D2D1_RECT_F rect{};
            if (placement == PULSE_UI_MOUNT_SIDEBAR) {
                rect = dock_rect(-1);
            } else if (placement == PULSE_UI_MOUNT_SIDEBAR_RIGHT) {
                rect = dock_rect(0);
            } else if (placement == PULSE_UI_MOUNT_BOTTOM) {
                rect = dock_rect(1);
            } else {
                rect = target->renderer.ContentRect(width, height);
            }
            return {static_cast<LONG>(rect.left), static_cast<LONG>(rect.top),
                static_cast<LONG>(rect.right), static_cast<LONG>(rect.bottom)};
        };
        auto sidebar = [target = &host, owner, layout_changed = std::move(layout_changed)](bool visible, int dock_override) {
            if (!IsWindow(owner)) return;
            if constexpr (requires { target->renderer.SetExtensionDockVisible(visible, dock_override); }) {
                target->renderer.SetExtensionDockVisible(visible, dock_override);
            } else {
                (void)dock_override;
                target->renderer.SetExtensionDockVisible(visible);
            }
            if (layout_changed) layout_changed();
            InvalidateRect(owner, nullptr, FALSE);
        };
        SyncHostLayout(owner, host.darkMode, host.accentColor, host.scale, std::move(bounds), std::move(sidebar));
    }
    bool IsSidebar() const;
    bool IsActiveDockTab() const;
    bool ActivateInDock();
    bool IsWorkspace() const;
    static bool SidebarOccupied(HWND owner);
    static void SetLegacySidebar(HWND owner, bool occupied);
    static ui::ExtensionDockView DockView(HWND owner);
    static bool ActivateDockTab(HWND owner, size_t index);
    static bool CloseDockTab(HWND owner, size_t index);
    bool Embed();
    bool ShowEmbedded(RECT bounds, bool dark, D2D1_COLOR_F accent, float scale, const ui::EmbeddedSurface& surface = {});
    void HideEmbedded();
    // Parked: shown outside the owner and drawn (ExtensionPanel::MountDocked), so ShowEmbedded
    // only moves it in. Returns whether it can move in without a black frame.
    bool MountEmbedded(RECT bounds, bool dark, D2D1_COLOR_F accent, float scale, const ui::EmbeddedSurface& surface);
    // Updates only the embedded surface on an already-open docked panel (no resize/MountDocked).
    void SetEmbeddedSurface(const ui::EmbeddedSurface& surface);
    bool IsEmbeddedScrolling() const noexcept;
    void ParkEmbedded();
    bool HasPanel(uint64_t id) const;
    // Embedded page, host side: read a state, commit one as the user would, or
    // click a node (its click subscribers run). False when no page is open.
    std::optional<std::string> EmbeddedState(const std::string &key) const;
    bool CommitEmbeddedState(const std::string &key, const std::string &value);
    bool ClickEmbedded(const std::string &node);
    void Stop();
    bool InCallback() const;
    HWND NodeWindow(const std::string &id) const;
    HWND Window() const;
    std::optional<UiNode> DataNode(const std::string &id) const;
    bool Snapshot(const std::wstring &path, bool dark, float scale, const std::string &reveal = {});
    bool SnapshotCurrent(const std::wstring &path);
    PulseUiMountInfo MountInfo() const;

  private:
    struct State;
    std::shared_ptr<State> state_;
    void SyncHostLayout(HWND owner, bool dark, D2D1_COLOR_F accent, float scale,
                        std::function<RECT(uint32_t)> bounds, std::function<void(bool, int)> sidebar);
};
} // namespace pulse::extensions::native
