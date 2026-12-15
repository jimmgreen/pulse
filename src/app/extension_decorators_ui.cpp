#include "extension_decorators_ui.h"
#include "extensions/vfs_path.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <utility>

namespace pulse::app {
namespace {

namespace decos = extensions::decorators;

uint64_t FileTimeTicks(const FILETIME& t) noexcept {
    return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

std::wstring FolderPrefix(const std::wstring& folder) {
    return !folder.empty() && (folder.back() == L'\\' || folder.back() == L'/')
        ? folder
        : folder + L"\\";
}

ui::DecoratorCorner CornerFromAbi(uint32_t hint) noexcept {
    switch (hint) {
    case PULSE_DECORATOR_CORNER_TOP_RIGHT: return ui::DecoratorCorner::TopRight;
    case PULSE_DECORATOR_CORNER_TOP_LEFT: return ui::DecoratorCorner::TopLeft;
    case PULSE_DECORATOR_CORNER_BOTTOM_RIGHT: return ui::DecoratorCorner::BottomRight;
    case PULSE_DECORATOR_CORNER_BOTTOM_LEFT: return ui::DecoratorCorner::BottomLeft;
    default: return ui::DecoratorCorner::Auto;
    }
}

size_t CornerSlotIndex(ui::DecoratorCorner corner) noexcept {
    switch (corner) {
    case ui::DecoratorCorner::TopRight: return 0;
    case ui::DecoratorCorner::TopLeft: return 1;
    case ui::DecoratorCorner::BottomRight: return 2;
    case ui::DecoratorCorner::BottomLeft: return 3;
    default: return 0;
    }
}

bool IsBuiltInOccupied(ui::DecoratorCorner corner, const ui::IconCornerOccupancy& occ) noexcept {
    switch (corner) {
    case ui::DecoratorCorner::TopRight: return occ.top_right;
    case ui::DecoratorCorner::TopLeft: return occ.top_left;
    case ui::DecoratorCorner::BottomRight: return occ.bottom_right;
    case ui::DecoratorCorner::BottomLeft: return occ.bottom_left;
    default: return occ.top_right;
    }
}

bool BuildSnapshotItem(const std::wstring& prefix,
                       const std::optional<extensions::vfs::ParsedVfsPath>& vfs_dir,
                       const fs::DirEntry& entry,
                       decos::Item& out) {
    if (vfs_dir) {
        out.path = !entry.full_path.empty() && extensions::vfs::IsVfsPath(entry.full_path)
            ? entry.full_path
            : extensions::vfs::JoinVfsChild(*vfs_dir, entry.name);
        if (out.path.empty()) return false;
    } else {
        out.path = prefix + entry.name;
    }
    if (!decos::IsEligiblePath(out.path)) return false;
    out.is_dir = entry.is_dir;
    out.size = entry.is_dir ? 0 : entry.size;
    out.mtime = FileTimeTicks(entry.mtime);
    return true;
}

float SanitizeWidthDip(float w) noexcept {
    if (!std::isfinite(w) || w <= 0.0f) return 0.0f;
    return w;
}

} // namespace

uint64_t ExtensionDecoratorsRevision() {
    return decos::Registry::Instance().Revision();
}

bool IsDecoratorEligiblePath(std::wstring_view path) noexcept {
    return decos::IsEligiblePath(path);
}

bool BuildDecoratorItem(const std::wstring& folder_path,
                        const fs::DirEntry& entry,
                        extensions::decorators::Item& out) {
    if (!decos::IsEligiblePath(folder_path)) return false;
    const auto vfs_dir = extensions::vfs::ParseVfsPath(folder_path);
    const std::wstring prefix = vfs_dir ? std::wstring() : FolderPrefix(folder_path);
    return BuildSnapshotItem(prefix, vfs_dir, entry, out);
}

ui::NameColorSource ResolveNameColorSource(bool high_contrast,
                                           bool has_git_mark,
                                           bool has_decorator_name_color,
                                           bool has_tag_tint) noexcept {
    if (high_contrast) return ui::NameColorSource::HighContrast;
    if (has_git_mark) return ui::NameColorSource::GitMark;
    if (has_decorator_name_color) return ui::NameColorSource::ExtensionDecorator;
    if (has_tag_tint) return ui::NameColorSource::TagTint;
    return ui::NameColorSource::DefaultText;
}

ui::ExtensionItemDecorationView MergeItemDecorations(
    const std::vector<extensions::decorators::ItemDecorationValue>& decorator_values,
    const std::vector<ui::ExtensionBadgeView>& column_badges) {
    ui::ExtensionItemDecorationView out;

    for (const auto& val : decorator_values) {
        if (!out.has_row_tint && !out.has_row_left_bar && (val.has_row_tint || val.has_row_left_bar)) {
            out.has_row_tint = val.has_row_tint;
            out.has_row_left_bar = val.has_row_left_bar;
            out.row_tone = val.row_tone;
            out.row_rgb = val.row_rgb;
            out.row_alpha = ui::ClampDecoratorRowAlpha(val.row_alpha);
        }
        if (!out.has_name_color && val.has_name_color) {
            out.has_name_color = true;
            out.name_tone = val.name_tone;
            out.name_rgb = val.name_rgb;
        }
        for (const auto& pill : val.pills) {
            if (out.pill_count >= ui::kDecoratorMaxMergedPills) break;
            if (pill.text.empty()) continue;
            auto& dst = out.pills[out.pill_count++];
            dst.text = pill.text;
            dst.tone = pill.tone;
            dst.rgb = pill.rgb;
        }
        for (const auto& badge : val.badges) {
            if (out.badge_count >= ui::kDecoratorMaxMergedBadges) break;
            if (!badge.shown || badge.icon == 0u) continue;
            auto& dst = out.badges[out.badge_count++];
            dst.icon = badge.icon;
            dst.tone = badge.tone;
            dst.corner_hint = CornerFromAbi(badge.corner_hint);
        }
    }

    for (const auto& badge : column_badges) {
        if (out.badge_count >= ui::kDecoratorMaxMergedBadges) break;
        if (badge.icon == 0u) continue;
        out.badges[out.badge_count++] = badge;
    }

    return out;
}

std::vector<ui::PlacedExtensionBadge> PlaceExtensionBadges(
    const ui::ExtensionBadgeView* badges,
    size_t count,
    float icon_dip,
    const ui::IconCornerOccupancy& occupied) {
    std::vector<ui::PlacedExtensionBadge> placed;
    if (!badges || count == 0) return placed;

    const size_t limit = icon_dip <= ui::kDecoratorCompactIconThresholdDip
        ? ui::kDecoratorMaxDetailsBadges
        : ui::kDecoratorMaxMergedBadges;
    const std::array<ui::DecoratorCorner, 4> kFallbackOrder = {
        ui::DecoratorCorner::TopRight,
        ui::DecoratorCorner::TopLeft,
        ui::DecoratorCorner::BottomRight,
        ui::DecoratorCorner::BottomLeft,
    };

    std::array<uint8_t, 4> corner_counts{};
    placed.reserve((std::min)(count, limit));

    for (size_t i = 0; i < count && placed.size() < limit; ++i) {
        const ui::ExtensionBadgeView& src = badges[i];
        if (src.icon == 0u) continue;

        ui::DecoratorCorner chosen = ui::DecoratorCorner::TopRight;
        if (src.corner_hint != ui::DecoratorCorner::Auto &&
            !IsBuiltInOccupied(src.corner_hint, occupied)) {
            chosen = src.corner_hint;
        } else if (src.corner_hint == ui::DecoratorCorner::Auto && !occupied.top_right) {
            chosen = ui::DecoratorCorner::TopRight;
        } else {
            // Hinted corner or primary TopRight is occupied by a built-in Pulse overlay.
            // Pick the first non-built-in corner with the fewest extension badges so far.
            bool found = false;
            uint8_t best_count = 255;
            for (const auto candidate : kFallbackOrder) {
                if (IsBuiltInOccupied(candidate, occupied)) continue;
                const uint8_t c = corner_counts[CornerSlotIndex(candidate)];
                if (!found || c < best_count) {
                    chosen = candidate;
                    best_count = c;
                    found = true;
                }
            }
            if (!found) {
                chosen = ui::DecoratorCorner::TopRight;
            }
        }

        const size_t slot = CornerSlotIndex(chosen);
        ui::PlacedExtensionBadge pb;
        pb.icon = src.icon;
        pb.tone = src.tone;
        pb.corner = chosen;
        pb.stack_index = corner_counts[slot]++;
        placed.push_back(pb);
    }

    for (auto& pb : placed) {
        pb.stack_count = corner_counts[CornerSlotIndex(pb.corner)];
    }
    return placed;
}

ui::BadgeCenterPoint ComputeExtensionBadgeCenter(float artwork_left,
                                                 float artwork_top,
                                                 float artwork_right,
                                                 float artwork_bottom,
                                                 float diameter,
                                                 const ui::PlacedExtensionBadge& placed) noexcept {
    const float inset = diameter * 0.25f;
    const float step = diameter * ui::kDecoratorBadgeOverlapStepRatio * static_cast<float>(placed.stack_index);
    ui::BadgeCenterPoint pt{};
    switch (placed.corner) {
    case ui::DecoratorCorner::TopLeft:
        pt.cx = artwork_left + inset + step;
        pt.cy = artwork_top + inset;
        break;
    case ui::DecoratorCorner::BottomRight:
        pt.cx = artwork_right - inset - step;
        pt.cy = artwork_bottom - inset;
        break;
    case ui::DecoratorCorner::BottomLeft:
        pt.cx = artwork_left + inset + step;
        pt.cy = artwork_bottom - inset;
        break;
    case ui::DecoratorCorner::TopRight:
    default:
        pt.cx = artwork_right - inset - step;
        pt.cy = artwork_top + inset;
        break;
    }
    return pt;
}

float MeasureInlinePillsWidthDip(bool details_view,
                                 float system_pill_width_dip,
                                 const float* ext_pill_widths_dip,
                                 size_t ext_pill_count) noexcept {
    const float sys_w = SanitizeWidthDip(system_pill_width_dip);
    if (!details_view || !ext_pill_widths_dip || ext_pill_count == 0) return sys_w;

    const size_t n = (std::min)(ext_pill_count, ui::kDecoratorMaxMergedPills);
    float ext_total = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        const float raw = SanitizeWidthDip(ext_pill_widths_dip[i]);
        if (raw <= 0.0f) continue;
        const float desired = (std::min)(raw, ui::kDecoratorPillMaxWidthDip);
        if (ext_total <= 0.0f) {
            ext_total = (std::min)(desired, ui::kDecoratorPillsMaxTotalWidthDip);
        } else {
            const float room = ui::kDecoratorPillsMaxTotalWidthDip - ext_total - ui::kDecoratorPillGapDip;
            if (desired <= room) {
                ext_total += ui::kDecoratorPillGapDip + desired;
            } else if (room >= ui::kDecoratorPillMinClippedWidthDip) {
                ext_total += ui::kDecoratorPillGapDip + room;
            }
        }
    }
    if (ext_total <= 0.0f) return sys_w;
    return sys_w > 0.0f ? (sys_w + ui::kDecoratorPillGapDip + ext_total) : ext_total;
}

ui::InlinePillBudgetResult BudgetInlinePills(bool details_view,
                                             float available_width_dip,
                                             float system_pill_width_dip,
                                             const float* ext_pill_widths_dip,
                                             size_t ext_pill_count) noexcept {
    ui::InlinePillBudgetResult res;
    const float avail = SanitizeWidthDip(available_width_dip);
    if (avail <= 0.0f) return res;

    const float sys_w = SanitizeWidthDip(system_pill_width_dip);
    float used = 0.0f;
    if (sys_w > 0.0f) {
        res.system_visible = true;
        res.system_width_dip = (std::min)(sys_w, avail);
        used = res.system_width_dip;
    }

    if (details_view && ext_pill_widths_dip && ext_pill_count > 0) {
        const size_t n = (std::min)(ext_pill_count, ui::kDecoratorMaxMergedPills);
        float ext_used = 0.0f;
        for (size_t i = 0; i < n; ++i) {
            const float raw = SanitizeWidthDip(ext_pill_widths_dip[i]);
            if (raw <= 0.0f) continue;
            const float gap = used > 0.0f ? ui::kDecoratorPillGapDip : 0.0f;
            const float ext_gap = ext_used > 0.0f ? ui::kDecoratorPillGapDip : 0.0f;
            const float desired = (std::min)(raw, ui::kDecoratorPillMaxWidthDip);
            const float avail_room = avail - used - gap;
            const float ext_room = ui::kDecoratorPillsMaxTotalWidthDip - ext_used - ext_gap;
            const float room = (std::min)(avail_room, ext_room);
            if (room <= 0.0f) break;
            float pill_w = 0.0f;
            if (desired <= room) {
                pill_w = desired;
            } else if (room >= ui::kDecoratorPillMinClippedWidthDip) {
                pill_w = room;
            } else {
                break;
            }
            res.extension_pills[i].visible = true;
            res.extension_pills[i].width_dip = pill_w;
            res.visible_extension_pills++;
            used += gap + pill_w;
            ext_used += ext_gap + pill_w;
        }
    }

    res.total_width_dip = used;
    return res;
}

std::vector<ui::DetailsExtensionSectionView> MergeDetailsSections(
    const std::vector<DetailsSectionCandidate>& candidates,
    const std::unordered_set<std::wstring>& collapsed_keys) {
    std::vector<ui::DetailsExtensionSectionView> out;
    out.reserve((std::min)(candidates.size(), ui::kDecoratorMaxDetailsSections));
    for (const auto& cand : candidates) {
        if (out.size() >= ui::kDecoratorMaxDetailsSections) break;
        if (!cand.value.present || cand.value.rows.empty()) continue;

        ui::DetailsExtensionSectionView sec;
        sec.section_id = ui::kDetailsExtensionSectionIdBase + static_cast<int>(out.size());
        sec.key = cand.key;
        sec.title = !cand.value.title.empty() ? cand.value.title : cand.fallback_title;
        sec.collapsed = !sec.key.empty() && collapsed_keys.contains(sec.key);

        const size_t row_count = (std::min)(cand.value.rows.size(), ui::kDecoratorMaxDetailsRows);
        sec.rows.reserve(row_count);
        for (size_t i = 0; i < row_count; ++i) {
            const auto& r = cand.value.rows[i];
            ui::DetailsExtensionRowView rv;
            rv.label = r.label;
            rv.value = r.value;
            rv.tone = r.tone;
            rv.monospace = r.monospace;
            sec.rows.push_back(std::move(rv));
        }
        out.push_back(std::move(sec));
    }
    return out;
}

bool ToggleDetailsExtensionCollapsed(std::unordered_set<std::wstring>& collapsed_keys,
                                     const std::vector<ui::DetailsExtensionSectionView>& sections,
                                     int section_id) {
    if (!ui::IsDetailsExtensionSectionId(section_id)) return false;
    for (const auto& sec : sections) {
        if (sec.section_id != section_id) continue;
        if (sec.key.empty()) return false;
        if (const auto it = collapsed_keys.find(sec.key); it != collapsed_keys.end()) {
            collapsed_keys.erase(it);
        } else {
            collapsed_keys.insert(sec.key);
        }
        return true;
    }
    return false;
}

bool QueryMergedItemDecoration(const extensions::decorators::Item& item,
                               ui::ExtensionItemDecorationView& out,
                               const LegacyBadgeCollector& legacy_badges,
                               extensions::decorators::Registry* registry) {
    out = ui::ExtensionItemDecorationView{};
    if (!decos::IsEligiblePath(item.path)) return false;
    auto& reg = registry ? *registry : decos::Registry::Instance();
    const auto providers = reg.List(decos::Kind::ItemDecorator);

    std::vector<decos::ItemDecorationValue> deco_values;
    deco_values.reserve(providers.size());
    for (const auto& info : providers) {
        decos::ItemDecorationValue val;
        if (reg.LookupItem(info.handle, item, val) == decos::Lookup::Ready) {
            deco_values.push_back(std::move(val));
        }
    }

    std::vector<ui::ExtensionBadgeView> column_badges;
    if (legacy_badges) {
        legacy_badges(item, column_badges);
    }

    if (deco_values.empty() && column_badges.empty()) return false;
    out = MergeItemDecorations(deco_values, column_badges);
    return !out.Empty();
}

std::function<bool(int source, ui::ExtensionItemDecorationView& out)>
BuildSnapshotDecorationLookup(const std::wstring& folder_path,
                              fs::SnapshotPtr snapshot,
                              LegacyBadgeCollector legacy_badges,
                              extensions::decorators::Registry* registry) {
    if (!snapshot || !decos::IsEligiblePath(folder_path)) return {};
    auto& reg = registry ? *registry : decos::Registry::Instance();
    const auto providers = reg.List(decos::Kind::ItemDecorator);
    if (providers.empty() && !legacy_badges) return {};

    struct PaneState {
        fs::SnapshotPtr snapshot;
        std::wstring prefix;
        std::optional<extensions::vfs::ParsedVfsPath> vfs_dir;
        std::vector<uint64_t> handles;
        LegacyBadgeCollector legacy_badges;
        decos::Registry* registry = nullptr;
    };

    auto state = std::make_shared<PaneState>();
    state->snapshot = std::move(snapshot);
    state->vfs_dir = extensions::vfs::ParseVfsPath(folder_path);
    if (!state->vfs_dir) state->prefix = FolderPrefix(folder_path);
    state->handles.reserve(providers.size());
    for (const auto& info : providers) state->handles.push_back(info.handle);
    state->legacy_badges = std::move(legacy_badges);
    state->registry = &reg;

    return [state](int source, ui::ExtensionItemDecorationView& out) -> bool {
        out = ui::ExtensionItemDecorationView{};
        if (!state->snapshot || source < 0 || static_cast<size_t>(source) >= state->snapshot->size()) {
            return false;
        }
        decos::Item item;
        if (!BuildSnapshotItem(state->prefix, state->vfs_dir, (*state->snapshot)[static_cast<size_t>(source)], item)) {
            return false;
        }
        std::vector<decos::ItemDecorationValue> deco_values;
        deco_values.reserve(state->handles.size());
        for (const uint64_t handle : state->handles) {
            decos::ItemDecorationValue val;
            if (state->registry->LookupItem(handle, item, val) == decos::Lookup::Ready) {
                deco_values.push_back(std::move(val));
            }
        }
        std::vector<ui::ExtensionBadgeView> column_badges;
        if (state->legacy_badges) {
            state->legacy_badges(item, column_badges);
        }
        if (deco_values.empty() && column_badges.empty()) return false;
        out = MergeItemDecorations(deco_values, column_badges);
        return !out.Empty();
    };
}

std::vector<ui::DetailsExtensionSectionView> QueryDetailsPanelSections(
    const std::wstring& path,
    bool is_dir,
    uint64_t size_bytes,
    uint64_t mtime_ticks,
    const std::unordered_set<std::wstring>& collapsed_keys,
    extensions::decorators::Registry* registry) {
    if (!decos::IsEligiblePath(path)) return {};
    auto& reg = registry ? *registry : decos::Registry::Instance();
    const auto providers = reg.List(decos::Kind::DetailsProvider);
    if (providers.empty()) return {};

    decos::Item item;
    item.path = path;
    item.is_dir = is_dir;
    item.size = is_dir ? 0 : size_bytes;
    item.mtime = mtime_ticks;

    std::vector<DetailsSectionCandidate> candidates;
    candidates.reserve(providers.size());
    for (const auto& info : providers) {
        decos::DetailsSectionValue val;
        if (reg.LookupDetails(info.handle, item, val) == decos::Lookup::Ready && val.present) {
            DetailsSectionCandidate cand;
            cand.key = info.Key();
            cand.fallback_title = info.title;
            cand.value = std::move(val);
            candidates.push_back(std::move(cand));
        }
    }
    return MergeDetailsSections(candidates, collapsed_keys);
}

} // namespace pulse::app
