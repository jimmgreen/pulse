#pragma once
#include "../../../../sdk/native/include/pulse/menu_path.hpp"
#include "../../../../sdk/native/include/pulse/commands.h"
#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::extensions::native::menu_tree {

template<class Command>
sdk::menu::Breadcrumb Path(const Command& command) noexcept {
    return (command.flags & PULSE_COMMAND_GROUP_SUBMENU) != 0
        ? sdk::menu::Split(command.group) : sdk::menu::Breadcrumb{};
}

// Move all commands sharing this package and root under one flyout. Indices
// stay in registration order, including direct leaves between deeper branches.
// The caller applies user visibility/placement preferences before projection.
template<class Row, class Command, class MakeBranch, class AddLeaf>
Row Project(const std::vector<Command>& commands, std::vector<bool>& placed,
            size_t first, MakeBranch make_branch, AddLeaf add_leaf) {
    struct Branch {
        std::string_view prefix;
        uint32_t icon = 0;
        std::vector<size_t> members;
    };
    const auto& head = commands[first];
    const auto root = Path(head).parts[0];
    Branch top{root, 0, {}};
    for (size_t i = first; i < commands.size(); ++i) {
        const auto& item = commands[i];
        if (placed[i] || item.package != head.package || Path(item).parts[0] != root) continue;
        placed[i] = true;
        top.members.push_back(i);
        if (!top.icon) top.icon = item.group_icon;
    }
    const auto render = [&](auto&& self, const Branch& node, size_t depth) -> Row {
        const auto labels = Path(commands[node.members.front()]);
        auto row = make_branch(labels.parts[depth], node.prefix, node.icon);
        std::vector<Branch> children;
        for (const auto index : node.members) {
            const auto& item = commands[index];
            const auto path = Path(item);
            if (depth + 1 == path.count) {
                children.push_back({{}, 0, {index}});
                continue;
            }
            const auto next = path.parts[depth + 1];
            const auto prefix = std::string_view(item.group).substr(0,
                static_cast<size_t>(next.data() - item.group.data()) + next.size());
            auto* child = static_cast<Branch*>(nullptr);
            for (auto& entry : children) {
                if (entry.prefix == prefix) { child = &entry; break; }
            }
            if (!child) child = &children.emplace_back(Branch{prefix, 0, {}});
            child->members.push_back(index);
            if (!child->icon) child->icon = item.group_icon;
        }
        for (const auto& child : children) {
            if (child.prefix.empty()) add_leaf(row.children, commands[child.members.front()]);
            else row.children.push_back(self(self, child, depth + 1));
        }
        return row;
    };
    return render(render, top, 0);
}

} // namespace pulse::extensions::native::menu_tree
