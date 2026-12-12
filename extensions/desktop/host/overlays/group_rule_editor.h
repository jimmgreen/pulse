#pragma once
#include "host/model/desktop_model.h"
#include <windows.h>
#include <functional>
#include <memory>

namespace pulse::desktop::overlays {

// A modeless, owner-thread window. The host owns state and may refresh or reorder
// groups while the editor is open. Only the callback commits the proposed rule.
class GroupRuleEditor {
public:
    using Apply = std::function<void(const std::string&, const model::GroupRule&)>;
    GroupRuleEditor();
    ~GroupRuleEditor();
    GroupRuleEditor(const GroupRuleEditor&) = delete;
    GroupRuleEditor& operator=(const GroupRuleEditor&) = delete;

    bool Open(HWND owner, const RECT& anchor_screen, const model::DesktopModelState& state,
              size_t group_index, Apply apply);
    void Close() noexcept;
    HWND Window() const noexcept;

private:
    struct Panel;
    std::unique_ptr<Panel> panel_;
};

} // namespace pulse::desktop::overlays
