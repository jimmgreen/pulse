#pragma once
#include "host/model/desktop_model.h"
#include <windows.h>
#include <functional>
#include <memory>

namespace pulse::desktop::overlays {

struct QuickFile {
    std::wstring path, name, section;
};

struct QuickActions {
    std::function<void(const std::wstring&)> open, preview;
    std::function<void(const std::vector<std::wstring>&)> drag;
    std::function<void(std::vector<model::DesktopProject>, std::wstring)> update;
};

class DesktopQuickAccess {
public:
    DesktopQuickAccess();
    ~DesktopQuickAccess();
    HWND Window() const noexcept;
    void Close() noexcept;
    bool Open(HWND owner, const model::DesktopModelState& state, std::vector<QuickFile> tray,
              QuickActions actions, int project = -1);
private:
    struct Panel;
    std::unique_ptr<Panel> panel_;
};

} // namespace pulse::desktop::overlays
