// extension_decorators_ui.h — Pure merge/arbitration rules and non-blocking UI
// bridge helpers for pulse.decorators (L2-A: file-list deep decorators +
// details-panel metadata cards). Zero GUI DLL dependencies so standalone tests
// can link extension_decorators_ui.cpp directly alongside decorator_registry.cpp.
#pragma once

#include "../fs/fs_snapshot.h"
#include "../ui/extension_decorator_types.h"
#include "extensions/decorator_registry.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace pulse::app {

// Moves whenever decorator/details values arrive or providers change.
uint64_t ExtensionDecoratorsRevision();

// Local absolute paths and valid mounted VFS paths only (excludes UNC & virtual).
bool IsDecoratorEligiblePath(std::wstring_view path) noexcept;

// Builds a decorators::Item from a directory snapshot entry.
bool BuildDecoratorItem(const std::wstring& folder_path,
                        const fs::DirEntry& entry,
                        extensions::decorators::Item& out);

// File name color precedence:
//   HighContrast > GitMark > ExtensionDecorator > TagTint > DefaultText.
ui::NameColorSource ResolveNameColorSource(bool high_contrast,
                                           bool has_git_mark,
                                           bool has_decorator_name_color,
                                           bool has_tag_tint) noexcept;

// Pure merge of all active item-decorator outputs plus legacy pulse.columns
// badges into a single PaneViewModel row payload:
// - Row tint / left bar: first provider specifying either wins (alpha clamped 0.04..0.14).
// - Name color: first provider specifying name color wins.
// - Inline pills: merged across providers up to 2.
// - Icon badges: merged across decorators + legacy column badges up to 3.
ui::ExtensionItemDecorationView MergeItemDecorations(
    const std::vector<extensions::decorators::ItemDecorationValue>& decorator_values,
    const std::vector<ui::ExtensionBadgeView>& column_badges = {});

// Pure 4-corner badge placement & icon-size convergence:
// - Details 16 DIP icons (icon_dip <= 20) converge to <= 2 badges; larger icons allow <= 3.
// - Avoids corners occupied by built-in Pulse overlays (bottom-left link, bottom-right
//   protected, top-left cloud/mtime, top-right mtime-when-cloud-top-left).
// - Auto badges prefer TopRight (primary slot) and fall back through free non-built-in
//   corners; badges sharing a corner receive stack_index 0..2 for 0.72*d horizontal stepping.
std::vector<ui::PlacedExtensionBadge> PlaceExtensionBadges(
    const ui::ExtensionBadgeView* badges,
    size_t count,
    float icon_dip,
    const ui::IconCornerOccupancy& occupied);

// Exact center point of a placed badge circle on an artwork rectangle.
// Matches MainRenderer::DrawExtensionBadge for TopRight stack_index 0 and steps
// horizontally inward by 0.72 * diameter for additional badges in the same corner.
ui::BadgeCenterPoint ComputeExtensionBadgeCenter(float artwork_left,
                                                 float artwork_top,
                                                 float artwork_right,
                                                 float artwork_bottom,
                                                 float diameter,
                                                 const ui::PlacedExtensionBadge& placed) noexcept;

// Desired total width (DIP) for the NameTrail badge slot (system pill + <=2 ext pills).
// Extension pills are Details-view only, single <= 96 DIP, gap 4 DIP, ext subtotal <= 180 DIP.
float MeasureInlinePillsWidthDip(bool details_view,
                                 float system_pill_width_dip,
                                 const float* ext_pill_widths_dip,
                                 size_t ext_pill_count) noexcept;

// Progressive width allocation for Details inline pills:
//   Priority: System Pill > Extension Pill 1 > Extension Pill 2.
ui::InlinePillBudgetResult BudgetInlinePills(bool details_view,
                                             float available_width_dip,
                                             float system_pill_width_dip,
                                             const float* ext_pill_widths_dip,
                                             size_t ext_pill_count) noexcept;

struct DetailsSectionCandidate {
    std::wstring key;            // "<package>/<id>"
    std::wstring fallback_title; // Provider registration title
    extensions::decorators::DetailsSectionValue value;
};

// Pure merge of details metadata sections (capped at 4 cards per file, 1..12 rows each,
// section_id = 100..103, collapse state keyed by stable "<package>/<id>").
std::vector<ui::DetailsExtensionSectionView> MergeDetailsSections(
    const std::vector<DetailsSectionCandidate>& candidates,
    const std::unordered_set<std::wstring>& collapsed_keys);

// Toggles collapse state for an extension details section (section_id >= 100).
// Returns true if section_id matched one of `sections`.
bool ToggleDetailsExtensionCollapsed(std::unordered_set<std::wstring>& collapsed_keys,
                                     const std::vector<ui::DetailsExtensionSectionView>& sections,
                                     int section_id);

// Optional callback for Wave 3.2 to inject legacy pulse.columns badges into the
// merged per-row lookup without coupling extension_decorators_ui.cpp to column_registry.cpp.
using LegacyBadgeCollector =
    std::function<void(const extensions::decorators::Item& item,
                       std::vector<ui::ExtensionBadgeView>& out)>;

// Non-blocking lookup + merge for a single item across all registered item decorators
// (and optional legacy column badges). Queues misses on background workers.
bool QueryMergedItemDecoration(const extensions::decorators::Item& item,
                               ui::ExtensionItemDecorationView& out,
                               const LegacyBadgeCollector& legacy_badges = nullptr,
                               extensions::decorators::Registry* registry = nullptr);

// Builds a non-blocking PaneViewModel::extension_decoration callback for a folder snapshot.
// Returns an empty functor when the folder is ineligible or no providers are active.
std::function<bool(int source, ui::ExtensionItemDecorationView& out)>
BuildSnapshotDecorationLookup(const std::wstring& folder_path,
                              fs::SnapshotPtr snapshot,
                              LegacyBadgeCollector legacy_badges = nullptr,
                              extensions::decorators::Registry* registry = nullptr);

// Non-blocking lookup + merge for the details panel's selected item (<=4 cards).
// Queues misses on background workers; returns empty for ineligible (UNC/virtual) paths.
std::vector<ui::DetailsExtensionSectionView> QueryDetailsPanelSections(
    const std::wstring& path,
    bool is_dir,
    uint64_t size_bytes,
    uint64_t mtime_ticks,
    const std::unordered_set<std::wstring>& collapsed_keys,
    extensions::decorators::Registry* registry = nullptr);

} // namespace pulse::app
