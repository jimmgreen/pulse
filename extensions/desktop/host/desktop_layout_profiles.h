// desktop_layout_profiles.h - Named snapshots live inside the desktop model. No path in
// a snapshot is resolved or opened while saving, matching monitors or switching layouts.
#pragma once

#include "host/model/desktop_model.h"

#include <algorithm>
#include <cwctype>
#include <unordered_set>
#include <utility>

namespace pulse::desktop {
namespace layout_profile_detail {

inline constexpr size_t kMaxProfiles = 12;
inline constexpr size_t kMaxName = 40;

inline std::wstring_view CleanName(std::wstring_view name) {
    constexpr std::wstring_view spaces = L" \t\r\n\u3000";
    const auto first = name.find_first_not_of(spaces);
    if (first == std::wstring_view::npos) return {};
    name = name.substr(first, name.find_last_not_of(spaces) - first + 1);
    if (name.size() > kMaxName || std::any_of(name.begin(), name.end(), [](wchar_t c) { return c < 32 || c == 127; })) {
        return {};
    }
    return name;
}

inline bool SameName(std::wstring_view a, std::wstring_view b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](wchar_t x, wchar_t y) { return std::towlower(x) == std::towlower(y); });
}

template<class State>
auto Find(State& state, std::wstring_view name) {
    const auto key = CleanName(name);
    return std::find_if(state.layout_profiles.begin(), state.layout_profiles.end(), [&](const auto& profile) {
        return !key.empty() && SameName(CleanName(profile.name), key);
    });
}

inline bool Decode(const model::LayoutProfile& profile, model::DesktopModelState& snapshot) {
    if (!model::DeserializeModelStateJson(profile.snapshot_json, snapshot, true)) return false;
    std::unordered_set<std::string> groups, tiles;
    for (const auto& group : snapshot.groups) {
        if (group.id.empty() || !groups.insert(group.id).second) return false;
    }
    for (const auto& tile : snapshot.tiles) {
        if (tile.id.empty() || !tiles.insert(tile.id).second) return false;
    }
    for (auto& item : snapshot.items) {
        if (item.path.empty()) return false;
        if (!item.pinned_group_id.empty() && item.pinned_group_id != model::kAppsTileGroupId &&
            !groups.contains(item.pinned_group_id)) item.pinned_group_id.clear();
    }
    return true;
}

// The taskbar may change the work area without changing the display arrangement. Device and
// signed DIP bounds, primary role and scale identify an arrangement independently of query order.
inline std::wstring MonitorKey(std::span<const model::MonitorWorkArea> monitors) {
    std::vector<std::wstring> parts;
    int primary_count = 0;
    for (const auto& m : monitors) {
        if (m.device_name.empty() || m.bounds.w <= 0 || m.bounds.h <= 0 || !m.dpi) return {};
        if (m.primary) ++primary_count;
        auto name = m.device_name;
        for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
        const auto prefix = std::to_wstring(name.size()) + L":" + name + L"@";
        if (std::any_of(parts.begin(), parts.end(), [&](const auto& p) { return p.starts_with(prefix); })) return {};
        parts.push_back(prefix + std::to_wstring(m.bounds.x) + L"," + std::to_wstring(m.bounds.y) + L"," +
                        std::to_wstring(m.bounds.w) + L"," + std::to_wstring(m.bounds.h) + L"," +
                        std::to_wstring(m.dpi) + (m.primary ? L",1" : L",0"));
    }
    if (primary_count != 1) return {};
    std::sort(parts.begin(), parts.end());
    std::wstring key;
    for (const auto& part : parts) key += part + L";";
    return key;
}

} // namespace layout_profile_detail

inline bool SaveLayoutProfile(model::DesktopModelState& state, std::wstring_view name, bool replace_existing = false) {
    const auto key = layout_profile_detail::CleanName(name);
    if (key.empty()) return false;
    const auto found = layout_profile_detail::Find(state, key);
    if (found != state.layout_profiles.end() && !replace_existing) return false;
    if (found == state.layout_profiles.end() && state.layout_profiles.size() >= layout_profile_detail::kMaxProfiles) {
        return false;
    }
    auto json = model::SerializeModelStateJson(state, true);
    if (json.empty()) return false;
    if (found == state.layout_profiles.end()) {
        state.layout_profiles.push_back({std::wstring(key), std::move(json), {}});
        state.active_layout_profile = state.layout_profiles.back().name;
    } else {
        found->snapshot_json = std::move(json);
        state.active_layout_profile = found->name;
    }
    return true;
}

inline bool SwitchLayoutProfile(model::DesktopModelState& state, std::wstring_view name) {
    const auto found = layout_profile_detail::Find(state, name);
    model::DesktopModelState snapshot;
    if (found == state.layout_profiles.end() || !layout_profile_detail::Decode(*found, snapshot)) return false;
    model::ApplyLayoutSnapshot(snapshot, state);
    state.active_layout_profile = found->name;
    return true;
}

inline bool DeleteLayoutProfile(model::DesktopModelState& state, std::wstring_view name) {
    const auto found = layout_profile_detail::Find(state, name);
    if (found == state.layout_profiles.end()) return false;
    if (layout_profile_detail::SameName(found->name, state.active_layout_profile)) state.active_layout_profile.clear();
    state.layout_profiles.erase(found);
    return true;
}

inline bool IsLayoutRemembered(const model::DesktopModelState& state, std::wstring_view name) {
    const auto found = layout_profile_detail::Find(state, name);
    return found != state.layout_profiles.end() && !found->monitor_key.empty() &&
           found->monitor_key == layout_profile_detail::MonitorKey(state.monitors);
}

inline bool RememberLayoutProfile(model::DesktopModelState& state, std::wstring_view name, bool enable) {
    const auto found = layout_profile_detail::Find(state, name);
    if (found == state.layout_profiles.end()) return false;
    if (!enable) {
        found->monitor_key.clear();
        return true;
    }
    auto key = layout_profile_detail::MonitorKey(state.monitors);
    model::DesktopModelState snapshot;
    if (key.empty() || !layout_profile_detail::Decode(*found, snapshot)) return false;
    for (auto& p : state.layout_profiles) {
        if (p.monitor_key == key) p.monitor_key.clear();
    }
    found->monitor_key = std::move(key);
    return true;
}

class LayoutProfileMonitor {
public:
    void Reset() {
        pending_.clear();
        settled_.clear();
        since_ = 0;
    }

    // A manual choice stays in effect until the topology actually changes. Brief disconnects
    // and half-enumerated monitor lists cannot displace a previously settled combination.
    std::wstring Observe(const model::DesktopModelState& state, uint64_t now_ms) {
        if (std::none_of(state.layout_profiles.begin(), state.layout_profiles.end(),
                         [](const auto& p) { return !p.monitor_key.empty(); })) {
            Reset();
            return {};
        }
        auto key = layout_profile_detail::MonitorKey(state.monitors);
        if (key.empty() || key == settled_) {
            pending_.clear();
            return {};
        }
        if (key != pending_ || now_ms < since_) {
            pending_ = std::move(key);
            since_ = now_ms;
            return {};
        }
        if (now_ms - since_ < 1500) return {};
        settled_ = std::move(key);
        pending_.clear();
        const model::LayoutProfile* match = nullptr;
        for (const auto& p : state.layout_profiles) {
            if (p.monitor_key != settled_) continue;
            if (match || layout_profile_detail::CleanName(p.name).empty()) return {};
            match = &p;
        }
        model::DesktopModelState snapshot;
        if (!match || !layout_profile_detail::Decode(*match, snapshot)) return {};
        return match->name;
    }

private:
    std::wstring pending_, settled_;
    uint64_t since_ = 0;
};

} // namespace pulse::desktop
