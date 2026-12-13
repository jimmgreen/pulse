#pragma once

#include "actions_adapter.h"
#include "../../app_model.h"
#include <tuple>
#include <utility>

namespace pulse::extensions::native {

// Updated in place on the owner thread. No file enumeration, model construction,
// retained directory listings or per-row comparisons on the session timer.
class ActionWorkspaceTracker {
    template<class T>
    static bool Update(T& saved, const T& current) {
        if (saved == current) return false;
        saved = current;
        return true;
    }

    struct PaneStamp {
        const app::Pane* pane = nullptr;
        std::weak_ptr<const std::vector<fs::DirEntry>> snapshot;
        std::wstring path, filter;
        std::tuple<uint64_t, uint64_t, bool> navigation{};
        std::tuple<uint64_t, int> selection{};
        std::tuple<ui::ViewMode, ui::SortColumn, ui::SortDirection, int, uint64_t,
                   uint64_t, bool, bool, bool, bool, bool, uint64_t> view{};

        uint32_t Observe(const app::Pane* value) {
            uint32_t changes = 0;
            if (Update(pane, value)) changes |= PULSE_WORKSPACE_LAYOUT;
            if (!value) return changes;
            const auto& t = value->view;
            const bool new_path = Update(path, t.current_path);
            const bool new_generation = Update(navigation, std::tuple{t.applied_generation, t.pending_generation, t.loading});
            if (new_path || new_generation || snapshot.owner_before(t.snapshot) || t.snapshot.owner_before(snapshot)) {
                snapshot = t.snapshot;
                changes |= PULSE_WORKSPACE_DIRECTORY;
            }
            if (Update(selection, std::tuple{t.selection_revision, t.FocusIndex()}))
                changes |= PULSE_WORKSPACE_SELECTION;
            const bool new_filter = Update(filter, t.filter_text);
            const auto tree_revision = t.tree ? static_cast<uint64_t>(t.tree->revision) : uint64_t{0};
            if (Update(view, std::tuple{t.view_mode, t.sort_column, t.sort_direction, t.group_by, t.group_collapse_rev,
                    t.view_generation, t.show_hidden_files, t.show_protected_os_files, t.wall,
                    t.compare_marks != nullptr, t.compare_diff_only, tree_revision}) || new_filter)
                changes |= PULSE_WORKSPACE_VIEW;
            return changes;
        }
    };

    struct LayoutStamp {
        const app::LayoutTab* tab = nullptr;
        const app::Pane* focused = nullptr;
        std::pair<bool, uint32_t> marker{};
        std::pair<app::LayoutPreset, int> layout{};
        std::vector<PaneStamp> panes;
        using Node = std::tuple<bool, app::SplitOrientation, float, app::Pane*>;
        std::vector<Node> nodes;

        void Visit(const app::SplitContainer* node, size_t& position, uint32_t& changes) {
            if (!node) return;
            const Node stamp{node->is_leaf, node->orientation, node->ratio, node->pane};
            if (position == nodes.size()) {
                nodes.push_back(stamp);
                changes |= PULSE_WORKSPACE_LAYOUT;
            } else if (Update(nodes[position], stamp)) {
                changes |= PULSE_WORKSPACE_LAYOUT;
            }
            ++position;
            if (!node->is_leaf) {
                Visit(node->first.get(), position, changes);
                Visit(node->second.get(), position, changes);
            }
        }

        uint32_t Observe(const app::LayoutTab* value, const app::Pane* focus) {
            uint32_t changes = 0;
            if (Update(tab, value)) changes |= PULSE_WORKSPACE_TABS;
            if (!value) return changes;
            if (Update(marker, std::pair{value->pinned, value->marker_rgb})) changes |= PULSE_WORKSPACE_TABS;
            if (Update(focused, focus)) changes |= PULSE_WORKSPACE_FOCUS;
            if (Update(layout, std::pair{value->layout, value->zoomed_pane_index})) changes |= PULSE_WORKSPACE_LAYOUT;
            size_t count = 0;
            Visit(value->root.get(), count, changes);
            if (nodes.size() != count) {
                changes |= PULSE_WORKSPACE_LAYOUT;
                nodes.resize(count);
            }
            if (panes.size() != value->panes.size()) {
                changes |= PULSE_WORKSPACE_LAYOUT;
                panes.resize(value->panes.size());
            }
            for (size_t i = 0; i < panes.size(); ++i) changes |= panes[i].Observe(value->panes[i].get());
            return changes;
        }
    };

    std::vector<LayoutStamp> layouts_;
    uint32_t active_ = UINT32_MAX;

public:
    void Observe(const app::WindowTabs& tabs, const app::Pane* focus, PulseActionWorkspaceEvent& out) {
        out = {};
        out.size = sizeof(out);
        out.tab_count = static_cast<uint32_t>(tabs.items.size());
        out.active_tab = tabs.Active() ? static_cast<uint32_t>(tabs.active) : UINT32_MAX;
        out.changed_tab = UINT32_MAX;
        if (Update(active_, out.active_tab)) out.changes |= PULSE_WORKSPACE_FOCUS;
        if (layouts_.size() != tabs.items.size()) {
            layouts_.resize(tabs.items.size());
            out.changes |= PULSE_WORKSPACE_TABS;
        }
        for (size_t i = 0; i < layouts_.size(); ++i) {
            const auto* tab = tabs.items[i].get();
            const auto* focused = i == tabs.active ? focus : (tab ? tab->FocusedPane() : nullptr);
            const uint32_t changed = layouts_[i].Observe(tab, focused);
            if (!changed) continue;
            out.changed_tab = (out.changes || (changed & PULSE_WORKSPACE_TABS)) ? UINT32_MAX : static_cast<uint32_t>(i);
            out.changes |= changed;
        }
    }
};

} // namespace pulse::extensions::native
