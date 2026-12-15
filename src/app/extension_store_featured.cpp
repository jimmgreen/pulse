// extension_store_featured.cpp - 发现's 精选 banner (extension_store_featured.h).
#include "extension_store_featured.h"

#include "app_state.h"
#include "extensions/quick_settings_model.h"
#include "../ui/extension_store_view.h"
#include "../ui/ui_motion.h"
#include "../ui/ui_view_model.h"

#include <algorithm>

namespace pulse {
namespace {

int SlideOf(const std::vector<std::string>& ids, const std::string& id) {
    const auto it = std::find(ids.begin(), ids.end(), id);
    return it == ids.end() ? -1 : static_cast<int>(it - ids.begin());
}

// The pointer on the banner: its ‹ › dots and bare surface, or anything of the slide's card
// (its buttons, its header, a quick setting); that item stands nowhere else on the page.
bool PointerOnBanner(const AppState& s) {
    using A = ui::PackAction;
    if (s.hoverRegion != ui::HitTestResult::SettingsPackAction) return false;
    const int a = s.hoverControlIndex;
    if (a >= static_cast<int>(A::StoreFeaturedCard) && a <= static_cast<int>(A::StoreFeaturedLast)) return true;
    const int item = s.store_featured_item;
    if (item >= 0 && (a == static_cast<int>(A::StoreItemBase) + item || a == static_cast<int>(A::StoreItemSettingsBase) + item ||
                      a == static_cast<int>(A::StoreItemDetailBase) + item))
        return true;
    size_t card = 0, ctrl = 0;
    return s.store_featured_quick >= 0 && extensions::DecodeQuickControlAction(a, card, ctrl) &&
           card == static_cast<size_t>(s.store_featured_quick);
}

void Frame(AppState& s) {
    if (s.framePump.Running()) s.framePump.Arm();
    else if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

void MoveTo(AppState& s, int next, int direction) {
    const auto& ids = s.store_featured_ids;
    if (ids.empty()) return;
    next = ((next % static_cast<int>(ids.size())) + static_cast<int>(ids.size())) % static_cast<int>(ids.size());
    const int current = (std::max)(0, SlideOf(ids, s.store_featured_id));
    const uint64_t now = GetTickCount64();
    s.store_featured_since = now;  // the new slide gets its whole dwell
    if (next == current) return;
    // With animations off the slide changes at once; otherwise it slides in.
    const bool animate = ui::motion::SystemAnimationsEnabled();
    s.store_featured_from_id = animate ? ids[static_cast<size_t>(current)] : std::string();
    s.store_featured_id = ids[static_cast<size_t>(next)];
    s.store_featured_direction = direction >= 0 ? 1 : -1;
    s.store_featured_move_at = now;
    Frame(s);
}

}  // namespace

void FillStoreFeatured(AppState& s, ui::ExtensionStoreView& view) {
    view.featured.clear();
    s.store_featured_ids.clear();
    s.store_featured_item = -1;
    s.store_featured_quick = -1;
    // Every listed extension, official ones first, in the catalog's order.
    for (const bool official : {true, false})
        for (size_t i = 0; i < view.items.size() && view.featured.size() < ui::ExtensionStoreView::kMaxFeatured; ++i) {
            const auto& item = view.items[i];
            if (item.official != official || item.name.empty()) continue;
            view.featured.push_back(static_cast<int>(i));
            s.store_featured_ids.push_back(item.id);
        }
    view.featured_index = 0;
    view.featured_from = -1;
    view.featured_progress = 1.0f;
    view.featured_direction = s.store_featured_direction;
    if (view.featured.empty()) return;
    const int current = SlideOf(s.store_featured_ids, s.store_featured_id);
    if (current < 0) {  // first view, or that item left the catalog
        s.store_featured_id = s.store_featured_ids.front();
        s.store_featured_from_id.clear();
    }
    view.featured_index = (std::max)(0, current);
    s.store_featured_item = view.featured[static_cast<size_t>(view.featured_index)];
    for (size_t q = 0; q < view.quick_cards.size(); ++q)
        if (view.quick_cards[q].item_index == s.store_featured_item) s.store_featured_quick = static_cast<int>(q);
    if (!s.store_featured_from_id.empty()) {
        const uint64_t elapsed = GetTickCount64() - s.store_featured_move_at;
        const int from = SlideOf(s.store_featured_ids, s.store_featured_from_id);
        if (from >= 0 && from != view.featured_index && elapsed < kStoreFeaturedMoveMs) {
            view.featured_from = from;
            view.featured_progress = static_cast<float>(elapsed) / static_cast<float>(kStoreFeaturedMoveMs);
        }
    }
}

bool TickStoreFeatured(AppState& s) {
    const uint64_t now = GetTickCount64();
    if (!s.store_featured_from_id.empty() && now - s.store_featured_move_at >= kStoreFeaturedMoveMs) {
        s.store_featured_from_id.clear();  // the move has landed: one last frame draws it settled
        if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
    }
    // 发现 on screen with the banner in view (scrolled past it, it waits instead of repainting unseen).
    const bool on_screen = s.store_catalog_visible && s.settings_store_browse && !s.settings_store_installed &&
                           !s.store_detail && s.store_featured_ids.size() > 1 && s.settings.scroll() < 240.0f * s.scale;
    // A choice list opened from the slide's card holds it too: its item must not slide away under it.
    const bool menu_open = s.menu && s.menu->IsOpen();
    const bool held = !on_screen || menu_open || PointerOnBanner(s) || !s.hwnd || GetForegroundWindow() != s.hwnd;
    if (held || s.store_featured_since == 0) {
        s.store_featured_since = now;  // the dwell starts over once released
    } else if (now - s.store_featured_since >= kStoreFeaturedDwellMs) {
        // Animations off: no rotation (only ‹ › and the dots move it). Asked only now, not every tick.
        if (ui::motion::SystemAnimationsEnabled()) StepStoreFeatured(s, 1);
        else s.store_featured_since = now;
    }
    return StoreFeaturedMoving(s);
}

void StepStoreFeatured(AppState& s, int delta) {
    const int current = (std::max)(0, SlideOf(s.store_featured_ids, s.store_featured_id));
    MoveTo(s, current + delta, delta);
}

void ShowStoreFeatured(AppState& s, int slide) {
    const int current = (std::max)(0, SlideOf(s.store_featured_ids, s.store_featured_id));
    MoveTo(s, slide, slide >= current ? 1 : -1);
}

bool StoreFeaturedMoving(const AppState& s) {
    return !s.store_featured_from_id.empty() && GetTickCount64() - s.store_featured_move_at < kStoreFeaturedMoveMs;
}

}  // namespace pulse
