#pragma once
#include "../ui/quick_preview_command.h"
#include <algorithm>

namespace pulse::app {

// Keep the classification of all rows separately from the small window of
// paths. Crossing the filmstrip window only materializes another window.
template<class KindAt, class EntryAt>
std::shared_ptr<const ui::QuickPreviewGallery> BuildQuickPreviewGallery(
    int current, int count, const std::shared_ptr<const void>& snapshot, const std::shared_ptr<const void>& order,
    const std::wstring& directory, const std::shared_ptr<const ui::QuickPreviewGallery>& old,
    KindAt kind_at, EntryAt entry_at) {
    if (current < 0 || current >= count) return {};
    std::shared_ptr<const ui::QuickPreviewMediaIndex> media;
    if (old && old->media && old->media->Matches(snapshot, order, directory, count)) {
        media = old->media;
        const int end = old->first + static_cast<int>(old->entries.size());
        if (current >= old->first && current < end &&
            (old->first == 0 || current - old->first >= 24) && (end == count || end - current > 24))
            return old;
    }
    if (!media) {
        auto index = std::make_shared<ui::QuickPreviewMediaIndex>();
        index->Reserve(count);
        for (int row = 0; row < count; ++row) index->Append(kind_at(row));
        if (snapshot) index->Bind(snapshot, order, directory);
        media = std::move(index);
    }
    auto result = std::make_shared<ui::QuickPreviewGallery>();
    result->media = std::move(media);
    constexpr int kSpan = 80;
    result->first = (std::max)(0, current - kSpan);
    const int last = current + (std::min)(kSpan, count - current - 1);
    result->entries.reserve(static_cast<size_t>(last - result->first + 1));
    for (int row = result->first; row <= last; ++row) result->entries.push_back(entry_at(row));
    return result;
}

} // namespace pulse::app
