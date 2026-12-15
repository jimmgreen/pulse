#pragma once
#include "../../../../sdk/native/include/pulse/settings_pages.h"
#include "ui_adapter.h"
namespace pulse::extensions::native {
class DiagnosticsSink;
struct SettingsPageDescriptor { uint64_t id = 0; std::wstring title; };
struct SettingsTabDescriptor {
    uint64_t id = 0;
    std::string tab_id;
    std::wstring title;
    std::string glyph;
    int32_t order = 0;
    bool operator==(const SettingsTabDescriptor&) const = default;
};
struct SettingsPageStatus {
    uint32_t kind = PULSE_SETTINGS_STATUS_NONE;
    std::wstring text;
    bool operator==(const SettingsPageStatus&) const = default;
};
class SettingsPagesAdapter {
public:
    SettingsPagesAdapter(HWND owner, bool dark, D2D1_COLOR_F accent, float scale, std::function<bool()> alive);
    ~SettingsPagesAdapter();
    void SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink);
    PulseStatus Query(uint32_t version, void* out, uint32_t size) const noexcept;
    std::optional<SettingsPageDescriptor> Page() const;
    std::vector<SettingsTabDescriptor> Tabs() const;
    SettingsPageStatus PageStatus(uint64_t page) const;
    bool HasSidePreview(uint64_t page) const;
    bool Show(uint64_t page, RECT bounds, bool dark, D2D1_COLOR_F accent, float scale, const ui::EmbeddedSurface& surface = {});
    // Every tab's views shown parked at bounds and drawn; true when page's can move in (or it
    // has none). Inactive tabs mount at parked_bounds (baseline, header_scroll == 0) only when
    // mount_parked is true so header scrolling never resizes or renders parked tabs.
    bool Mount(uint64_t page, RECT bounds, bool dark, D2D1_COLOR_F accent, float scale,
               const ui::EmbeddedSurface& surface, const RECT* parked_bounds = nullptr,
               bool mount_parked = true);
    // Pushes an updated EmbeddedSurface to only the currently active visible tab + its split preview.
    void UpdateActiveSurface(uint64_t page, const ui::EmbeddedSurface& surface);
    // True while the active tab (or its split preview) is running its smooth-scroll pump.
    bool IsActiveScrolling(uint64_t page) const noexcept;
    void Hide();
    // Every shown view parked outside the owner (UiAdapter::ParkEmbedded); Show brings it back.
    void Park();
    void Close();
    bool InCallback() const;
    UiAdapter& Ui();
    // The page's own state, read or edited by the host for the user (store views).
    std::optional<std::string> State(const std::string& key) const;
    bool CommitState(const std::string& key, const std::string& value);
    bool Click(const std::string& node);
private:
    struct AdapterState;
    std::shared_ptr<AdapterState> state_;
};
}
