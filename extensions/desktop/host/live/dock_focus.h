// dock_focus.h - 专注模式's log: who asked for attention while the user was focusing, told when it ends.
#pragma once
#include "host/render/liquid_dock_bar.h"

#include <string>
#include <utility>
#include <vector>

namespace pulse::desktop::live {

class DockFocusLog {
public:
    // Marks already showing when focus starts were seen before; they do not count.
    void Begin(const render::LiquidDockBarState& dock);
    // Counts marks that appeared since the last call, by app name. A mark that went away and comes
    // back counts again (a second message after the user answered the first elsewhere).
    void Note(const render::LiquidDockBarState& dock);
    // "专注期间：微信 2 次、QQ 1 次" or "专注期间没有新的提醒".
    std::wstring Summary() const;
    const std::vector<std::pair<std::wstring, int>>& Missed() const noexcept { return missed_; }

private:
    std::vector<std::wstring> showing_; // "i:" + Dock key / "t:" + tray key
    std::vector<std::pair<std::wstring, int>> missed_;
};

} // namespace pulse::desktop::live
