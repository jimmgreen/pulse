#include "host/live/dock_device_use.h"

#include <cwctype>

namespace pulse::desktop::live {

namespace {
std::wstring FileName(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}
bool EndsWithExe(const std::wstring& p) noexcept {
    return p.size() > 4 && _wcsicmp(p.c_str() + p.size() - 4, L".exe") == 0;
}
} // namespace

bool CapabilityUseMatchesDockItem(const CapabilityUse& use, const render::DockBarItem& item) noexcept {
    if (item.kind != render::DockBarItemKind::App || item.is_ghost) return false;
    try {
        if (!use.package.empty()) {
            if (item.aumid.empty()) return false;
            const size_t bang = item.aumid.find(L'!');
            const std::wstring family = item.aumid.substr(0, bang);
            return _wcsicmp(family.c_str(), use.package.c_str()) == 0;
        }
        if (use.exe_path.empty() || !EndsWithExe(item.launch_path)) return false;
        if (_wcsicmp(use.exe_path.c_str(), item.launch_path.c_str()) == 0) return true;
        return _wcsicmp(FileName(use.exe_path).c_str(), FileName(item.launch_path).c_str()) == 0;
    } catch (...) {
        return false;
    }
}

bool ApplyDockCapabilityUse(render::LiquidDockBarState& dock, const std::vector<CapabilityUse>& uses) {
    std::vector<std::wstring> mic, cam;
    for (const auto& it : dock.items) {
        bool m = false, c = false;
        for (const auto& u : uses) {
            if (!CapabilityUseMatchesDockItem(u, it)) continue;
            m = m || u.microphone;
            c = c || u.camera;
        }
        if (m) mic.push_back(it.key);
        if (c) cam.push_back(it.key);
    }
    const bool changed = mic != dock.mic_item_keys || cam != dock.cam_item_keys;
    dock.mic_item_keys = std::move(mic);
    dock.cam_item_keys = std::move(cam);
    return changed;
}

} // namespace pulse::desktop::live
