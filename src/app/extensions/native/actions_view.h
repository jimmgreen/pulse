#pragma once
#include "actions_adapter.h"
#include "../../app_model.h"
#include "../../../fs/device_path.h"
#include <algorithm>
#include <limits>

namespace pulse::extensions::native {

inline PulseStatus ValidateActionDirectory(const app::Tab* tab) noexcept {
    if (!tab) return PULSE_ERROR_STATE;
    if (tab->current_path.empty() || fs::IsVirtualPath(tab->current_path) ||
        fs::IsDevicePath(tab->current_path) || tab->content_results ||
        tab->search_entries || tab->search_content_active) return PULSE_ERROR_UNAVAILABLE;
    if (tab->loading || !tab->snapshot || tab->snapshot_path != tab->current_path)
        return PULSE_ERROR_STATE;
    return PULSE_OK;
}

// One revision per attachment. Never keep the directory or a potentially large
// filter map alive after navigation. All row mapping comes from the pane model.
class ActionsView {
    const app::Pane* pane_ = nullptr;
    std::weak_ptr<const std::vector<fs::DirEntry>> snapshot_;
    std::weak_ptr<const ui::PaneViewModel::FilterMap> filter_map_;
    std::weak_ptr<const ui::ListGroups> groups_;
    std::wstring directory_, filter_;
    uint64_t generation_ = 0, view_generation_ = 0, selection_ = 0;
    int focus_ = -1;
    ui::ViewMode mode_{};
    ui::SortColumn sort_{};
    ui::SortDirection direction_{};
    uint32_t total_ = 0;
    // Each collapsed group adds a gap in the display-to-model row mapping.
    struct Gap { uint32_t at, skipped; };
    std::vector<Gap> gaps_;

    static uint32_t SortColumn(ui::SortColumn column) noexcept {
        switch (column) {
        case ui::SortColumn::Name: return PULSE_ACTION_SORT_NAME;
        case ui::SortColumn::Mtime: return PULSE_ACTION_SORT_MODIFIED;
        case ui::SortColumn::Type: return PULSE_ACTION_SORT_TYPE;
        case ui::SortColumn::Size: return PULSE_ACTION_SORT_SIZE;
        case ui::SortColumn::Created: return PULSE_ACTION_SORT_CREATED;
        case ui::SortColumn::Accessed: return PULSE_ACTION_SORT_ACCESSED;
        default: return PULSE_ACTION_SORT_OTHER;
        }
    }

    static uint64_t Ticks(FILETIME t) noexcept {
        return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    }

    template<class T>
    static bool SameOwner(const std::weak_ptr<T>& saved, const std::shared_ptr<T>& live) noexcept {
        // An expired map is not the same thing as an unfiltered view.
        return !saved.owner_before(live) && !live.owner_before(saved);
    }

    void Capture(const app::Pane& pane, const ui::PaneViewModel& view) {
        const auto& tab = pane.view;
        pane_ = &pane;
        snapshot_ = tab.snapshot;
        filter_map_ = view.filter_map;
        groups_ = view.groups;
        directory_ = tab.current_path;
        filter_ = tab.filter_text;
        generation_ = tab.applied_generation;
        view_generation_ = tab.view_generation;
        selection_ = tab.selection_revision;
        focus_ = tab.FocusIndex();
        mode_ = view.view_mode;
        sort_ = view.sort_column;
        direction_ = view.sort_direction;
        total_ = static_cast<uint32_t>(view.EntryCount());
        if (const auto* groups = view.Groups()) {
            uint32_t skipped = 0;
            for (const auto& group : *groups) {
                if (!group.collapsed) continue;
                const auto at = static_cast<uint32_t>(group.first) - skipped;
                skipped += static_cast<uint32_t>(group.count);
                gaps_.push_back({at, skipped});
            }
            total_ -= skipped;
        }
    }

    PulseStatus Resolve(const app::Pane* pane, const app::PlacesCatalog* places,
                        ui::PaneViewModel& view, bool begin = false) const {
        if (!pane) return PULSE_ERROR_STATE;
        const auto& tab = pane->view;
        const auto status = ValidateActionDirectory(&tab);
        // Switching to an unsupported view invalidates a pending scan. Only
        // starting a new scan there should report an unavailable capability.
        if (status != PULSE_OK) return begin ? status : PULSE_ERROR_STATE;
        // Details also builds a tree for a flat listing. Only an expanded tree
        // has a combined snapshot with children outside the granted directory.
        const auto* tree = tab.TreeEntries();
        if ((tree && tree != tab.snapshot.get()) ||
            tab.EntryCount() > static_cast<size_t>((std::numeric_limits<int>::max)()))
            return begin ? PULSE_ERROR_UNAVAILABLE : PULSE_ERROR_STATE;
        if (tree && (tab.tree->built_revision != tab.tree->revision || !tab.filter_text.empty() ||
                     tab.EffectiveGroup() || tab.compare_marks)) return PULSE_ERROR_STATE;
        if (!begin && (pane_ != pane || !SameOwner(snapshot_, tab.snapshot) ||
            directory_ != tab.current_path || filter_ != tab.filter_text ||
            generation_ != tab.applied_generation || view_generation_ != tab.view_generation ||
            selection_ != tab.selection_revision || focus_ != tab.FocusIndex())) return PULSE_ERROR_STATE;
        app::FillPaneViewModel(view, *pane, places);
        if (view.snapshot != tab.snapshot) return PULSE_ERROR_STATE;
        if (!begin && (!SameOwner(filter_map_, view.filter_map) || !SameOwner(groups_, view.groups) ||
            mode_ != view.view_mode || sort_ != view.sort_column || direction_ != view.sort_direction))
            return PULSE_ERROR_STATE;
        return PULSE_OK;
    }

    int Source(const ui::PaneViewModel& view, uint32_t row) const {
        if (row >= total_) return -1;
        const auto it = std::upper_bound(gaps_.begin(), gaps_.end(), row,
            [](uint32_t value, const Gap& gap) { return value < gap.at; });
        const uint32_t skipped = it == gaps_.begin() ? 0 : (it - 1)->skipped;
        return view.SourceIndex(static_cast<int>(row + skipped));
    }

public:
    PulseStatus Validate(const app::Pane* pane, const app::PlacesCatalog* places, ui::PaneViewModel& view) const {
        return Resolve(pane, places, view);
    }

    PulseStatus Read(const app::Pane* pane, const app::PlacesCatalog* places, bool begin,
                     uint32_t offset, uint32_t limit, ActionViewResult& result) {
        ui::PaneViewModel view;
        const auto status = Resolve(pane, places, view, begin);
        if (status != PULSE_OK) return status;
        ActionsView next;
        if (begin) next.Capture(*pane, view);
        const auto& state = begin ? next : *this;
        if (offset > state.total_) return PULSE_ERROR_ARGUMENT;
        const auto count = (std::min)(limit, state.total_ - offset);
        result.directory = json::Utf8(state.directory_);
        result.filter = json::Utf8(state.filter_);
        if (result.directory.empty() || (!state.filter_.empty() && result.filter.empty()))
            return PULSE_ERROR_STATE;
        result.page.total = state.total_;
        result.page.view_mode = static_cast<uint32_t>(view.view_mode);
        result.page.sort_column = SortColumn(view.sort_column);
        result.page.descending = view.sort_direction == ui::SortDirection::Desc;
        result.items.reserve(count);
        result.names.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const int source = state.Source(view, offset + i);
            if (!pane->view.EntryVisible(source)) return PULSE_ERROR_STATE;
            const auto& entry = (*view.snapshot)[static_cast<size_t>(source)];
            result.names.push_back(json::Utf8(entry.name));
            if (result.names.back().empty()) return PULSE_ERROR_STATE;
            PulseActionViewItem item{};
            if (entry.is_dir) item.flags |= PULSE_ACTION_ITEM_DIRECTORY;
            if (entry.is_reparse) item.flags |= PULSE_ACTION_ITEM_REPARSE;
            if (pane->view.IsSelected(source)) item.flags |= PULSE_ACTION_ITEM_SELECTED;
            if (source == state.focus_) item.flags |= PULSE_ACTION_ITEM_FOCUSED;
            item.size_bytes = entry.size;
            item.modified_filetime = Ticks(entry.mtime);
            item.created_filetime = Ticks(entry.ctime);
            item.accessed_filetime = Ticks(entry.atime);
            item.attributes = entry.attrs;
            result.items.push_back(item);
        }
        if (begin) *this = std::move(next);
        return PULSE_OK;
    }

    PulseStatus Reveal(const app::Pane* pane, const app::PlacesCatalog* places, uint32_t row, int& source) const {
        ui::PaneViewModel view;
        const auto status = Resolve(pane, places, view);
        if (status != PULSE_OK) return status;
        source = Source(view, row);
        return pane->view.EntryVisible(source) ? PULSE_OK : PULSE_ERROR_ARGUMENT;
    }

    PulseStatus Apply(app::Pane* pane, const app::PlacesCatalog* places, uint32_t mode,
                      std::span<const uint32_t> rows) const {
        ui::PaneViewModel view;
        const auto status = Resolve(pane, places, view);
        if (status != PULSE_OK) return status;
        auto& tab = pane->view;
        std::vector<int> indices;
        indices.reserve(rows.size());
        for (const auto row : rows) {
            const int source = Source(view, row);
            if (!tab.EntryVisible(source)) return PULSE_ERROR_ARGUMENT;
            if ((mode == PULSE_ACTION_SELECT_ADD && tab.IsSelected(source)) ||
                (mode == PULSE_ACTION_SELECT_REMOVE && !tab.IsSelected(source))) continue;
            indices.push_back(source);
        }
        if (mode == PULSE_ACTION_SELECT_REPLACE) tab.SelectIndices(indices);
        else if (!indices.empty()) tab.InvertIndices(indices);
        return PULSE_OK;
    }
};

} // namespace pulse::extensions::native
