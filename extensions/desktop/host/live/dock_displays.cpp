#include "host/live/dock_displays.h"

#include <algorithm>

namespace pulse::desktop::live {

std::wstring DisplayDeviceInterfaceId(const std::wstring& device_name) {
    if (device_name.empty()) return {};
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    // The first monitor on that adapter output; its interface path stays the same across replugging.
    if (EnumDisplayDevicesW(device_name.c_str(), 0, &dd, EDD_GET_DEVICE_INTERFACE_NAME) && dd.DeviceID[0]) {
        std::wstring id = dd.DeviceID;
        for (auto& ch : id) ch = static_cast<wchar_t>(towlower(ch));
        return id;
    }
    return {};
}

std::wstring DisplayFriendlyName(const std::wstring& device_name) {
    if (device_name.empty()) return {};
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    if (EnumDisplayDevicesW(device_name.c_str(), 0, &dd, 0) && dd.DeviceString[0]) return dd.DeviceString;
    return {};
}

std::vector<DockDisplay> DockDisplaysFor(const std::vector<MonitorRects>& monitors) {
    std::vector<DockDisplay> out;
    out.reserve(monitors.size());
    for (const auto& m : monitors) {
        DockDisplay d;
        d.device_name = m.device_name;
        d.id = DisplayDeviceInterfaceId(m.device_name);
        if (d.id.empty()) d.id = m.device_name;
        d.bounds = m.bounds;
        d.work = m.work;
        d.primary = m.primary;
        out.push_back(std::move(d));
    }
    return out;
}

int PrimaryDockDisplay(const std::vector<DockDisplay>& displays) noexcept {
    for (size_t i = 0; i < displays.size(); ++i) {
        if (displays[i].primary) return static_cast<int>(i);
    }
    return displays.empty() ? -1 : 0;
}

int FindDockDisplay(const std::vector<DockDisplay>& displays, const std::wstring& id) noexcept {
    if (id.empty()) return -1;
    for (size_t i = 0; i < displays.size(); ++i) {
        if (_wcsicmp(displays[i].id.c_str(), id.c_str()) == 0) return static_cast<int>(i);
    }
    return -1;
}

int ResolveDockDisplay(const std::vector<DockDisplay>& displays, uint8_t mode, const std::wstring& fixed_id,
                       const std::wstring& follow_id) noexcept {
    int idx = -1;
    if (mode == kDockDisplayFixed) idx = FindDockDisplay(displays, fixed_id);
    else if (mode == kDockDisplayFollow) idx = FindDockDisplay(displays, follow_id);
    return idx >= 0 ? idx : PrimaryDockDisplay(displays);
}

bool AtDockDisplayEdge(uint8_t side, POINT p, const RECT& b, LONG margin) noexcept {
    if (p.x < b.left || p.x >= b.right || p.y < b.top || p.y >= b.bottom) return false;
    margin = std::max<LONG>(1, margin);
    switch (side) {
    case 1: return p.x < b.left + margin;
    case 2: return p.x >= b.right - margin;
    default: return p.y >= b.bottom - margin;
    }
}

int StepDockFollow(const std::vector<DockDisplay>& displays, int current, POINT pointer, uint8_t side, LONG margin,
                   uint64_t now_ms, uint64_t delay_ms, DockFollowState& state) noexcept {
    int at = -1;
    for (size_t i = 0; i < displays.size(); ++i) {
        if (static_cast<int>(i) != current && AtDockDisplayEdge(side, pointer, displays[i].bounds, margin)) {
            at = static_cast<int>(i);
            break;
        }
    }
    if (at < 0) {
        state = {};
        return -1;
    }
    if (state.candidate != at) {
        state.candidate = at;
        state.since_ms = now_ms;
        return -1;
    }
    if (now_ms - state.since_ms < delay_ms) return -1;
    state = {};
    return at;
}

std::vector<DockDisplay> SplitForTest(const std::vector<DockDisplay>& displays) {
    if (displays.size() != 1) return displays;
    const DockDisplay& d = displays.front();
    const LONG mid = d.bounds.left + (d.bounds.right - d.bounds.left) / 2;
    DockDisplay a = d, b = d;
    a.bounds.right = mid;
    a.work.right = std::min(a.work.right, mid);
    a.primary = true;
    b.bounds.left = mid;
    b.work.left = std::max(b.work.left, mid);
    b.primary = false;
    b.id = L"test:second-screen";
    b.device_name = L"\\\\.\\TEST2";
    return {a, b};
}

} // namespace pulse::desktop::live
