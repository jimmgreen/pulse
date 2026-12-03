#include "../app/quick_preview_navigation.h"
#include "../app/quick_preview_gallery_model.h"
#include <cstdio>

int main() {
    using pulse::app::QuickPreviewNavigationTarget;
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        failures += !ok;
    };
    check(QuickPreviewNavigationTarget(0, 3, -1) == -1 &&
          QuickPreviewNavigationTarget(2, 3, 1) == -1,
          "first/last boundary produces no preview update target");
    check(QuickPreviewNavigationTarget(0, 1, -1) == -1 &&
          QuickPreviewNavigationTarget(0, 1, 1) == -1,
          "single-item preview never restarts on navigation");
    check(QuickPreviewNavigationTarget(0, 3, 1) == 1 &&
          QuickPreviewNavigationTarget(1, 3, -1) == 0 &&
          QuickPreviewNavigationTarget(1, 3, 1) == 2,
          "normal navigation keeps its neighboring view index");
    check(QuickPreviewNavigationTarget(-1, 0, 1) == -1 &&
          QuickPreviewNavigationTarget(0, 0, -1) == -1,
          "empty listing has no navigation target");
    check(QuickPreviewNavigationTarget(-1, 3, -1) == 0 &&
          QuickPreviewNavigationTarget(-1, 3, 1) == 1 &&
          QuickPreviewNavigationTarget(-1, 1, 1) == 0,
          "missing selection preserves existing first-row fallback");
    check(QuickPreviewNavigationTarget(0, 3, 0) == 1,
          "zero direction retains forward-navigation behavior");
    // Reuse depends on the complete view order, not just its size or endpoints.
    using namespace pulse::ui;
    auto snapshot = std::make_shared<int>();
    auto order = std::make_shared<int>();
    std::shared_ptr<const QuickPreviewGallery> gallery;
    constexpr int count = 1031;
    int classifications = 0, paths = 0;
    const auto build = [&](int row, auto snap, auto map, const wchar_t* directory) {
        return pulse::app::BuildQuickPreviewGallery(row, count, snap, map, directory, gallery,
            [&](int i) { ++classifications; return static_cast<uint8_t>(i % 3); },
            [&](int i) { ++paths; QuickPreviewGalleryEntry e; e.path = std::to_wstring(i); return e; });
    };
    gallery = build(400, snapshot, order, L"A");
    const auto first = gallery;
    bool ranks = true;
    int running[3]{};
    for (int row = 0; row < count; ++row) {
        const int kind = row % 3;
        if (kind) { ++running[0]; ++running[kind]; }
        for (int filter = 0; filter < 3; ++filter)
            ranks &= gallery->media->Rank(row, filter) == (kind && (!filter || kind == filter) ? running[filter] : 0);
    }
    check(ranks && gallery->media->Count(0) == running[0] && gallery->media->Count(1) == running[1] &&
          gallery->media->Count(2) == running[2] && gallery->media->Rank(count, 0) == 0, "filtered ranks and totals across eight prefix boundaries");
    gallery = build(401, snapshot, order, L"A");
    check(gallery == first && classifications == count && paths == 161, "adjacent step performs no row or path rebuild");
    gallery = build(901, snapshot, order, L"A");
    check(gallery != first && first->media == gallery->media && gallery->entries[901 - gallery->first].path == L"901" &&
          classifications == count && paths == 322, "distant jump refreshes paths only");
    check(build(901, snapshot, std::make_shared<int>(), L"A")->media != gallery->media &&
          build(901, std::make_shared<int>(), order, L"A")->media != gallery->media &&
          build(901, snapshot, order, L"B")->media != gallery->media,
          "new order, new snapshot and new directory each invalidate reuse");
    order.reset();
    check(build(901, snapshot, order, L"A")->media != gallery->media, "expired order is not an unfiltered listing");
    check(build(901, nullptr, order, L"A")->media != gallery->media && !build(-1, snapshot, order, L"A"),
          "mutable results and missing rows never use the old entry list");
    return failures ? 1 : 0;
}
