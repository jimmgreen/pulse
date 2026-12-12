#include "../app/listing_selection_restore.h"
#include <cstdio>
#include <numeric>
namespace pulse::app { std::wstring GetPulseDataDir() { return {}; } }
static int CheckBulkSelection() {
    using namespace pulse;
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        failures += !ok;
    };
    app::Tab tab;
    tab.current_path = L"C:\\fixture";
    auto rows = std::make_shared<std::vector<fs::DirEntry>>(20000);
    tab.SetSnapshot(rows);
    std::vector<int> all(rows->size());
    std::iota(all.begin(), all.end(), 0);
    const auto initial_buckets = tab.selected.bucket_count();
    tab.SelectIndices(all);
    check(tab.all_selected && tab.selected_index == 0 && tab.selection_anchor == 0 &&
          tab.selected.bucket_count() == initial_buckets && tab.SelectedCount() == 20000,
          "selecting the full listing retains no per-row hash table");
    tab.InvertIndices(all);
    check(!tab.all_selected && tab.SelectedCount() == 0 && tab.selected_index == -1 &&
          tab.selection_anchor == -1 && tab.selected.bucket_count() == initial_buckets,
          "inverting all rows clears selection and focus without retaining buckets");
    tab.InvertIndices(all);
    check(tab.all_selected && tab.IsSelected(19999), "inverting an empty selection selects every row");
    tab.InvertIndices({2, 2, 4, -1, 20000});
    check(!tab.all_selected && !tab.IsSelected(2) && !tab.IsSelected(4) && tab.SelectedCount() == 19998,
          "partial inversion from all ignores duplicates and invalid rows");
    tab.SelectOnly(1);
    check(tab.IsSelected(1) && tab.selected.bucket_count() == initial_buckets,
          "returning to one item releases the large selection table");
    auto mixed_rows = std::make_shared<std::vector<fs::DirEntry>>(4);
    (*mixed_rows)[2].attrs = FILE_ATTRIBUTE_HIDDEN;
    tab.SetSnapshot(mixed_rows);
    tab.SelectIndices({0, 1, 2, 3});
    check(tab.SelectedIndices() == std::vector<int>({0, 1, 3}), "a complete index range still excludes hidden files");
    tab.InvertIndices({3, 2, 3, 1});
    check(tab.SelectedIndices() == std::vector<int>({0}) && tab.selected_index == 0,
          "inverting only a subset keeps the selection outside it");
    tab.SetShowHiddenFiles(true);
    tab.SelectIndices({3, 1, 1, 0});
    check(!tab.all_selected && tab.SelectedCount() == 3 && tab.selected_index == 3,
          "a repeated index cannot stand in for a missing row");
    tab.SelectIndices({3, 2, 1, 0});
    check(tab.all_selected && tab.selected_index == 3 && tab.selection_anchor == 3,
          "an unordered full selection preserves its first row as focus");
    tab.ClearSelection();
    tab.tree = std::make_shared<app::DetailsTree>();
    tab.tree->base = mixed_rows;
    tab.tree->combined = std::make_shared<std::vector<fs::DirEntry>>(5);
    tab.tree->base_size = 4;
    tab.tree->placeholder = {2};
    tab.SelectIndices({0, 1, 2, 3, 4});
    check(!tab.all_selected && tab.SelectedCount() == 4 && !tab.IsSelected(4),
          "the tree's more row cannot enter a bulk selection");
    tab.InvertIndices({0, 1, 2, 3, 4});
    check(tab.SelectedCount() == 0, "inversion also skips the tree's more row");
    return failures;
}

int main() {
    using namespace pulse;
    int failures = CheckBulkSelection();
    for (const auto* path : {L"C:\\fixture", L"pulse:recycle", L"pulse:search", L"pulse:starred"}) {
        for (int mode = 0; mode < 4; ++mode) {
            app::Tab tab; tab.current_path = path;
            auto entries = std::make_shared<std::vector<fs::DirEntry>>(3);
            for (int i = 0; i < 3; ++i) {
                auto& e = (*entries)[i];
                e.name = fs::IsVirtualPath(path) ? L"same.txt" : std::to_wstring(i);
                e.full_path = L"C:\\original\\" + std::to_wstring(i);
                if (tab.current_path == L"pulse:recycle") {
                    e.full_path = L"C:\\original\\same.txt";
                    e.recycle_path = L"C:\\$Recycle.Bin\\" + std::to_wstring(i);
                }
            }
            tab.SetSnapshot(entries); tab.SelectIndices({0, 1});
            app::CapturePendingListingSelection(tab);
            if (mode == 0) tab.SelectOnly(2);
            if (mode == 1) tab.ClearSelection();
            if (mode == 3) {
                tab.pending_selected_names = {L"arrival"};
                tab.pending_selected_name = L"arrival";
                tab.pending_selection_revision = tab.selection_revision;
            }
            auto restore = app::TakeListingSelection(tab, path);
            auto fresh = std::make_shared<std::vector<fs::DirEntry>>(*entries);
            std::swap((*fresh)[0], (*fresh)[2]);
            if (mode == 3) (*fresh)[0].name = L"arrival";
            tab.SetSnapshot(fresh); app::RestoreListingSelection(tab, restore);
            const auto selected = tab.SelectedIndices();
            bool ok = (mode == 0 || mode == 3) ? selected.size() == 1 && selected[0] == 0 :
                mode == 1 ? selected.empty() : selected.size() == 2 && !tab.IsSelected(0);
            std::printf("[%s] %ls mode=%d\n", ok ? "PASS" : "FAIL", path, mode);
            failures += !ok;
        }
    }
    return failures ? 1 : 0;
}
