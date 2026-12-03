#pragma once
#include "../app/app_navigation.h"
#include "../fs/drive_presence.h"

namespace pulse {
inline bool CheckStaleVolumeResults(AppState& s, const std::wstring& removed_root, app::Tab& active,
                                    app::Tab& background, app::Tab& other) {
    const auto from_old_medium = fs::NormalizePath(removed_root + L"late-worker");
    const auto old_rows = std::make_shared<std::vector<fs::DirEntry>>(1);
    old_rows->front().name = L"stale-queued-before-removal.txt";
    const auto other_rows = other.snapshot;
    const auto other_generation = other.pending_generation;
    const auto other_selection = other.selected_index;
    const auto background_generation = background.pending_generation;
    app::WorkResult late{};
    late.path = from_old_medium;
    late.generation = 1;  // The real fixture was already listed before removal.
    late.snapshot = old_rows;
    ApplyWorkerResult(s, late);
    if (s.store.Peek(from_old_medium) || !active.current_path.empty() || !background.current_path.empty() ||
        active.snapshot == old_rows || background.snapshot == old_rows ||
        background.pending_generation != background_generation) return false;

    // A This PC enumeration started before unplug knows the old letter. Its
    // results must be filtered before either cache publication or UI delivery.
    app::WorkResult drives{};
    drives.generation = 1;
    auto rows = std::make_shared<std::vector<fs::DirEntry>>();
    fs::DirEntry removed, phone;
    removed.full_path = removed_root;
    phone.full_path = L"pulse:device:unrelated";
    rows->push_back(std::move(removed));
    rows->push_back(std::move(phone));
    drives.snapshot = rows;
    const auto before = s.store.Peek(L"");
    ApplyWorkerResult(s, drives);
    return s.store.Peek(L"") == before && active.snapshot != rows && background.snapshot != rows &&
        other.snapshot == other_rows && other.pending_generation == other_generation &&
        other.selected_index == other_selection;
}
} // namespace pulse
