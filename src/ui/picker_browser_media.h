#pragma once

#include "../app/browser_column_prefs.h"
#include "../app/browser_media.h"
#include "../app/picker_list_order.h"
#include "../common/localization.h"

namespace pulse::ui {

// Both root and expanded tree listings sort on the picker loader thread.
inline auto PickerRowOrder(const PickerListOrder& order, const std::wstring& folder, bool media) {
    return [order, folder, media](std::vector<PickerEntry>& entries, const std::vector<fs::DirEntry>& rows) {
        app::OrderPickerEntries(entries, rows, folder, order, media && app::browser_media::Eligible(folder)
            ? app::browser_media::SortKeys : nullptr);
    };
}

// Presentation lasts for one dialog. Share the versioned cache and worker
// jobs with tabs. Keep the old single-photo hint below the profile threshold.
class PickerBrowserMedia {
public:
    ~PickerBrowserMedia() { Reset(); }
    void Reset() {
        if (state_) app::media::Cancel(this);
        state_.reset();
        resort_ = false;
    }
    void Bind(PaneViewModel& pane, const app::BrowserColumnPrefs& prefs, bool supported, bool sorting) {
        pane.extension_columns.clear();
        pane.extension_cell = {};
        pane.media_columns = 0;
        pane.media_layout = {};
        pane.media_cell = {};
        if (!supported || !prefs.media_columns || !pane.snapshot) { Reset(); return; }
        if (!state_ || state_->snapshot != pane.snapshot || state_->path != pane.path || sorting != sorting_) {
            Reset();
            sorting_ = sorting;
            const auto global_revision = app::media::Revision();
            revision_ = app::media::Revision(pane.path);
            state_ = app::browser_media::Build(this, pane.snapshot, pane.path, prefs.media_views, sorting, true);
            if (state_->nested) revision_ = global_revision;
        }
        app::browser_media::Decorate(pane, state_, prefs.media_views);
        if (!state_->dimensions_only) return;
        pane.extension_columns.push_back({L"pulse.picker/dimensions", l10n::Get(l10n::StringId::ColumnMediaDims), 112.0f});
        pane.extension_cell = [state = state_](int source, size_t column, std::wstring& text, uint32_t& tone) {
            if (column != 0) return false;
            text = app::browser_media::Cell(*state, source, SortColumn::MediaDims);
            tone = 0;
            return !text.empty();
        };
    }
    bool Changed() {
        if (!state_ || !state_->reading) return false;
        const auto revision = state_->nested ? app::media::Revision() : app::media::Revision(state_->path);
        if (revision == revision_) return false;
        revision_ = revision;
        resort_ = sorting_;
        return true;
    }
    // A remembered media sort may initially have no cached keys. Project
    // the now-known values onto existing rows, without re-opening the folder
    // or revalidating the filename. Caller defers during pointer gestures.
    bool PendingSort(const fs::SnapshotPtr& current) const {
        return resort_ && state_ && state_->snapshot == current;
    }
    std::vector<size_t> Permutation(const PickerListOrder& order) {
        if (!state_ || !resort_) return {};
        const auto now = GetTickCount64();
        if (now - last_sort_ < 400) return {};
        resort_ = false;
        last_sort_ = now;
        const auto& rows = *state_->snapshot;
        if (rows.size() < 2 || rows.size() > 20000) return {};
        std::vector<PickerEntry> indices(rows.size());
        for (size_t i = 0; i < rows.size(); ++i) indices[i].source = i;
        app::OrderPickerEntries(indices, rows, state_->path, order, app::browser_media::SortKeys);
        std::vector<size_t> result;
        result.reserve(indices.size());
        bool changed = false;
        for (const auto& entry : indices) {
            if (entry.source != result.size()) changed = true;
            result.push_back(entry.source);
        }
        if (!changed) result.clear();
        return result;
    }
    void Reordered(const fs::SnapshotPtr& snapshot) {
        auto next = std::make_shared<app::MediaColumnsState>(*state_);
        next->snapshot = snapshot;
        state_ = std::move(next);
    }
#ifdef PULSE_WITH_TEST_HOOKS
    bool DimensionsOnly() const { return state_ && state_->dimensions_only; }
    std::wstring Cell(int source) const {
        return state_ ? app::browser_media::Cell(*state_, source, SortColumn::MediaDims) : std::wstring{};
    }
#endif
private:
    std::shared_ptr<const app::MediaColumnsState> state_;
    uint64_t revision_ = 0;
    bool sorting_ = false, resort_ = false;
    uint64_t last_sort_ = 0;
};

} // namespace pulse::ui
