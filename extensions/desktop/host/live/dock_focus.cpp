#include "host/live/dock_focus.h"

#include <algorithm>

namespace pulse::desktop::live {

namespace {
struct Showing {
    std::wstring id;
    std::wstring name;
};

std::vector<Showing> CurrentMarks(const render::LiquidDockBarState& dock) {
    std::vector<Showing> out;
    for (const auto& m : dock.item_attention) {
        if (m.muted) continue; // 免打扰: the user asked not to hear about it
        std::wstring name;
        for (const auto& it : dock.items) {
            if (it.key == m.key) {
                name = it.title;
                break;
            }
        }
        out.push_back({L"i:" + m.key, name.empty() ? m.key : name});
    }
    for (const auto& m : dock.sys_attention) {
        if (m.quiet || m.muted) continue; // the same app's Dock icon already counts it (or is muted)
        std::wstring name;
        for (const auto& app : dock.sys_snap.tray_apps) {
            if (app.key == m.key) {
                name = app.title;
                break;
            }
        }
        out.push_back({L"t:" + m.key, name.empty() ? m.key : name});
    }
    return out;
}
} // namespace

void DockFocusLog::Begin(const render::LiquidDockBarState& dock) {
    showing_.clear();
    missed_.clear();
    for (auto& s : CurrentMarks(dock)) showing_.push_back(std::move(s.id));
}

void DockFocusLog::Note(const render::LiquidDockBarState& dock) {
    std::vector<std::wstring> now;
    for (auto& s : CurrentMarks(dock)) {
        if (std::find(showing_.begin(), showing_.end(), s.id) == showing_.end()) {
            auto hit = std::find_if(missed_.begin(), missed_.end(), [&](const auto& p) { return p.first == s.name; });
            if (hit != missed_.end()) {
                ++hit->second;
            } else {
                missed_.emplace_back(s.name, 1);
            }
        }
        now.push_back(std::move(s.id));
    }
    showing_ = std::move(now);
}

std::wstring DockFocusLog::Summary() const {
    if (missed_.empty()) return L"专注期间没有新的提醒";
    std::wstring s = L"专注期间：";
    for (size_t i = 0; i < missed_.size(); ++i) {
        if (i) s += L"、";
        s += missed_[i].first + L" " + std::to_wstring(missed_[i].second) + L" 次";
    }
    return s;
}

} // namespace pulse::desktop::live
