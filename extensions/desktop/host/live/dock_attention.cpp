#include "host/live/dock_attention.h"

#include <algorithm>

namespace pulse::desktop::live {

namespace {
const render::DockAttentionMark* FindMark(const std::vector<render::DockAttentionMark>& marks,
                                          const std::wstring& key) noexcept {
    for (const auto& m : marks) {
        if (m.key == key) return &m;
    }
    return nullptr;
}

bool SamePath(const std::wstring& a, const std::wstring& b) noexcept {
    return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

bool Has(const std::vector<std::wstring>& keys, const std::wstring& key) noexcept {
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

// A flashing Dock app: its processes and path, so its tray icon can follow its marks.
struct OnDock {
    std::vector<DWORD> pids;
    const std::wstring* path = nullptr;
    bool muted = false;
    bool snoozed = false;
};
} // namespace

bool ResolveDockAttention(const ShellAttentionTracker& tracker, render::LiquidDockBarState& dock, double now_ms) {
    std::vector<render::DockAttentionMark> items;
    std::vector<render::DockAttentionMark> tray;
    std::vector<OnDock> on_dock;

    if (!tracker.Empty()) {
        for (auto& it : dock.items) {
            if (it.kind != render::DockBarItemKind::App || it.is_ghost || it.key.empty() || it.windows.empty()) continue;
            if (!tracker.MatchesWindows(it.windows)) continue;
            OnDock d;
            d.muted = Has(dock.muted_item_keys, it.key);
            d.snoozed = Has(dock.snoozed_item_keys, it.key);
            for (HWND w : it.windows) {
                DWORD pid = 0;
                if (w && GetWindowThreadProcessId(w, &pid) && pid) d.pids.push_back(pid);
            }
            d.path = &it.launch_path;
            if (!d.snoozed) {
                const auto* prev = FindMark(dock.item_attention, it.key);
                items.push_back({it.key, prev ? prev->since_ms : now_ms, d.muted, d.muted});
                // one bounce per new request; none while focusing or muted
                if (!prev && !dock.focus_mode && !d.muted) it.bounce_start_ms = now_ms;
            }
            on_dock.push_back(std::move(d));
        }
        for (const auto& app : dock.sys_snap.tray_apps) {
            if (app.key.empty() || !tracker.Matches(app)) continue;
            const auto owner = std::find_if(on_dock.begin(), on_dock.end(), [&](const OnDock& d) {
                return (app.pid && std::find(d.pids.begin(), d.pids.end(), app.pid) != d.pids.end()) ||
                       (d.path && SamePath(*d.path, app.exe_path));
            });
            if (owner != on_dock.end() && owner->snoozed) continue;
            const auto* prev = FindMark(dock.sys_attention, app.key);
            tray.push_back({app.key, prev ? prev->since_ms : now_ms, owner != on_dock.end(),
                            owner != on_dock.end() && owner->muted});
        }
    }

    const bool changed = items != dock.item_attention || tray != dock.sys_attention;
    dock.item_attention = std::move(items);
    dock.sys_attention = std::move(tray);
    return changed;
}

} // namespace pulse::desktop::live
